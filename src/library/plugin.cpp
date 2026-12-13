#include "playback/playback.hpp"
#include "catalog/sync.hpp"
#include "ui/list_scroll.hpp"
#include "ui/split_pane_preview.hpp"
#include "ui/dpi.hpp"
#include "ui/touch_input.hpp"
#include "media/artwork.hpp"
#include "catalog/browse_sort.hpp"
#include "catalog/collection.hpp"
#include "library/server_icons.hpp"
#include "library/about_window.hpp"
#include "library/report_columns.hpp"
#include "library/filename_columns.hpp"
#include "library/backup_dialog.hpp"
#include "library/jukebox_dialog.hpp"
#include "library/missing_tracks.hpp"
#include "library/internet_radio.hpp"
#include "library/scan_window.hpp"
#include "library/share_window.hpp"
#include "library/user_access.hpp"
#include "library/saved_queue.hpp"
#include "library/smart_playlist_dialog.hpp"
#include "library/ordinary_playlist.hpp"
#include "ui/view_editor.hpp"
#include "ui/dialog_form.hpp"
#include "host/jump_to_file.hpp"
#include "host/library/export_menu.hpp"
#include "host/host_metadata.hpp"
#include "resources/resources.h"
#include "tangerine_product.h"
#include "playback/input_bridge.hpp"
#include <fstream>
#include <shared_mutex>

#include <commctrl.h>
#include <oleacc.h>
#include <algorithm>
#include <chrono>
#include <cctype>
#include <climits>
#include <condition_variable>
#include <deque>
#include <future>
#include <functional>
#include <iterator>
#include <optional>
#include <random>
#include <set>
#include <thread>
#include <tuple>

#include "host/ml_sdk.hpp"
#include "host/host_profile.hpp"
#include "host/host_player.hpp"
#include "host/host_library.hpp"
#include "storage/migrations.hpp"

namespace tangerine {
namespace {

constexpr wchar_t pluginName[] = TS_PRODUCT_NAME_W;
constexpr auto viewReady = WM_APP + 1;
constexpr auto profilesChanged = WM_APP + 2;
constexpr auto selectionChanged = WM_APP + 5;
constexpr auto artworkViewportChanged = WM_APP + 6;
constexpr auto detailsReady = WM_APP + 7;
constexpr auto filtersChanged = WM_APP + 8;
constexpr auto populateTiles = WM_APP + 9;
constexpr auto dividerReleased = WM_APP + 10;
constexpr auto inputDevicesChanged = WM_APP + 11;
constexpr auto albumHeaderChanged = WM_APP + 12;
constexpr auto playlistEditFinished = WM_APP + 13;
constexpr UINT_PTR playlistMenuTimer = 7;
constexpr UINT_PTR playbackTimer = 0x7151;
constexpr UINT_PTR viewTimer = 1;
constexpr UINT viewRefreshMs = 2000;
constexpr UINT_PTR searchTimer = 2;
constexpr UINT_PTR splitTimer = 4;
constexpr UINT_PTR coverSettleTimer = 5;
constexpr UINT_PTR coverRetryTimer = 6;
constexpr UINT coverSettleMs = 100;
constexpr UINT_PTR playerSubclass = 0x7151;
using Clock = std::chrono::steady_clock;
HostPlayer hostPlayer;
HostLibrary hostLibrary;

int init();
void quit();
INT_PTR message(int type, INT_PTR a, INT_PTR b, INT_PTR c);

char description[] = TS_PRODUCT_NAME " v" TS_VERSION_STRING;
winampMediaLibraryPlugin plugin = [] {
    winampMediaLibraryPlugin descriptor{};
#ifdef MLHDR_VER_OLD
    // These SDKs also define a later ABI with a UTF-16 description.
    descriptor.version = MLHDR_VER_OLD;
#else
    descriptor.version = MLHDR_VER;
#endif
    descriptor.description = description;
    descriptor.init = init;
    descriptor.quit = quit;
    descriptor.MessageProc = message;
    return descriptor;
}();

wacup::LibraryExportMenu exportMenu;

// WACUP uses this flag for the checkbox on its Media Library plug-ins page.
bool libraryDisabled = false;
auto pluginProfile() {
    const auto profile = settingsDirectory(plugin.hwndWinampParent);
    if (profile.empty()) throw Error("The player did not provide its profile directory.");
    return profile / L"profile.ini";
}

void setLibraryDisabled(bool disabled) {
    if (!WritePrivateProfileStringW(L"Plugins", L"ml_tangerinestream.dll", disabled ? L"1" : nullptr,
                                    pluginProfile().c_str()))
        throw Error("Windows could not change the Media Library plug-in setting.");
    libraryDisabled = disabled;
}

InputExtensions enabledExtensions() {
    return hostPlayer.inputExtensions();
}

LRESULT library(UINT command, WPARAM value = 0) {
    return SendMessageW(plugin.hwndLibraryParent, WM_ML_IPC, value, command);
}

bool skinWindow(HWND hwnd, UINT type, UINT style = 0) {
    return hostLibrary.skin(hwnd, type, style);
}

struct Category {
    BrowseKind kind;
    const wchar_t* name;
    int iconResource;
};

constexpr Category categories[] = {
    {BrowseKind::albums, L"Albums", IDB_NAV_ALBUMS},
    {BrowseKind::genres, L"Genres", IDB_NAV_GENRES},
    {BrowseKind::albumArtists, L"Album Artists", IDB_NAV_ALBUM_ARTISTS},
    {BrowseKind::artists, L"Artists", IDB_NAV_ARTISTS},
    {BrowseKind::tracks, L"Tracks", IDB_NAV_TRACKS},
    {BrowseKind::folders, L"Folders", IDB_NAV_FOLDERS},
    {BrowseKind::playlists, L"Playlists", IDB_NAV_PLAYLISTS},
    {BrowseKind::favorites, L"Favorites", IDB_NAV_FAVORITES},
    {BrowseKind::radio, L"Internet Radio", IDB_NAV_RADIO},
    {BrowseKind::offline, L"Offline Cache", IDB_NAV_OFFLINE},
};

BrowseLocation categoryLocation(BrowseKind kind) {
    for (const auto& category : categories)
        if (category.kind == kind) return {kind, {}, utf8(category.name)};
    return {BrowseKind::albums, {}, "Albums"};
}

void showError(HWND window, const std::exception& error) {
    MessageBoxW(window, wide(error.what()).c_str(), pluginName, MB_OK | MB_ICONERROR);
}

INT_PTR CALLBACK sharingLinkForm(HWND hwnd, UINT msg, WPARAM w, LPARAM l) {
    const HWND address = GetDlgItem(hwnd, IDC_URL);
    if (msg == WM_INITDIALOG) {
        hostLibrary.skin(hwnd, SKINNEDWND_TYPE_DIALOG, 0);
        hostLibrary.skin(address, SKINNEDWND_TYPE_WINDOW, 0);
        for (int id : {IDC_COPY_LINK, IDCANCEL})
            hostLibrary.skin(GetDlgItem(hwnd, id), SKINNEDWND_TYPE_BUTTON, 0);
        SetWindowTextW(address, reinterpret_cast<const wchar_t*>(l));
        SetFocus(address);
        SendMessageW(address, EM_SETSEL, 0, -1);
        return FALSE;
    }
    if (msg == WM_COMMAND && (LOWORD(w) == IDC_COPY_LINK || LOWORD(w) == IDOK)) {
        SendMessageW(address, EM_SETSEL, 0, -1);
        SendMessageW(address, WM_COPY, 0, 0);
        return TRUE;
    }
    if (msg == WM_COMMAND && LOWORD(w) == IDCANCEL) {
        EndDialog(GetParent(hwnd), IDCANCEL);
        return TRUE;
    }
    return FALSE;
}

std::string getText(HWND dialog, int item) {
    return utf8(dialogText(dialog, item));
}

struct Navigation {
    BrowseKind category;
    Id server;
    bool branch;
    bool revealOnFirstClick = false;
    std::string library{};
};

struct ServerBranch {
    Id server;
    std::string name;
    UINT_PTR treeItem = 0;
    MusicLibraries libraries{};
};

struct SearchResult {
    HWND view = nullptr;
    std::shared_ptr<BrowsePage> rows;
    std::shared_ptr<const BrowsePage> projectedRows;
    ViewProjection projection;
    std::optional<ViewOptions> layout;
    SortChoice sort{};
    std::map<Id, std::uint64_t> revisions;
    CustomTagFields customTags;
    bool serverHasDiscNumbers = false;
    std::string error;
#ifdef TANGERINE_DEBUG_TIMING
    double seconds = 0;
#endif
};
using ReadList = std::function<SearchResult(const Cancelled&)>;
struct Search {
    HWND view;
    std::uint64_t serial;
    ReadList read;
};

struct AlbumResultTracks {
    std::shared_ptr<const BrowsePage> source;
    std::optional<std::vector<int>> selectedRows;

    size_t size() const { return selectedRows ? selectedRows->size() : source->tracks.size(); }
    const Track& at(size_t index) const { return source->tracks[selectedRows ? (*selectedRows)[index] : index]; }
};

struct ViewDetails {
    ViewProjection projection;
    bool refitReports = true;
    std::shared_ptr<const AlbumResultTracks> preview;
    std::vector<size_t> previewOrder;
    std::string previewSort;
    std::set<std::string> previewTagNames;
    std::optional<std::map<Id, std::string>> cacheChanges;
    std::string error;
};
ViewDetails orderedPreview(std::shared_ptr<const AlbumResultTracks> tracks, const std::string& setting) {
    ViewDetails result;
    result.preview = std::move(tracks);
    result.previewSort = setting;
    for (size_t row = 0; row < result.preview->size(); ++row)
        for (const auto& tag : result.preview->at(row).metadata.customTags) result.previewTagNames.insert(tag.first);
    if (!setting.empty()) {
        const auto sort = savedSort(BrowseKind::albumTracks, setting, defaultSort(BrowseKind::playlistTracks));
        const auto& selection = result.preview->selectedRows;
        result.previewOrder = sortIndices(result.preview->source->tracks, sort, sort.descending, selection ? &*selection : nullptr);
    }
    return result;
}
using ViewTask = std::function<ViewDetails(const std::function<bool()>&)>;

struct Playing {
    Track track;
    int playlistPosition = -1;
    int outputPosition = 0;
    int state = 0;
    std::int64_t listened = 0;
    std::int64_t started = 0;
    Clock::time_point sampled;
    bool listenQueued = false;
};

struct ServiceStatus {
    std::string listenSubmissionError, favorites, downloads, playback;
};

enum class SelectionAction { play, enqueue, drop, pin, unpin };

struct PlaylistChoices {
    std::vector<ServerPlaylist> destinations, containing;
    std::wstring destinationError, lookupError;
};

struct SelectionJob {
    SelectionAction action;
    mlDropItemStruct drop;
    HWND target;
    std::future<std::vector<Track>> tracks;
};

class App {
public:
    App(const std::filesystem::path& profile, api_service* services, ServerRecovery recovery = ServerRecovery::automatic)
        : store(profile, recovery), playback(store, profile), artwork(store, http, plugin.hwndWinampParent, services),
          hostMetadata(services, store, playback, artwork) {
        try {
            refreshInputs();
            browser = std::thread([this] { browse(); });
            maintenance = std::thread([this] { maintain(); });
            listenWorker = std::thread([this] { submitPendingListens(); });
        } catch (...) {
            stop();
            throw;
        }
    }
    ~App() { stop(); finishPlayback(); }

    void search(HWND view, ReadList read) {
        {
            std::scoped_lock lock(searchMutex);
            request = Search{view, ++serial, std::move(read)};
            result.reset();
        }
        searchReady.notify_one();
    }
    std::optional<SearchResult> takeResult(HWND view) {
        std::scoped_lock lock(searchMutex);
        if (!result || result->view != view) return {};
        auto ready = std::move(result);
        result.reset();
        return ready;
    }
    void submitDetails(HWND view, ViewTask task) {
        {
            std::scoped_lock lock(searchMutex);
            ++detailsSerial;
            detailsView = view;
            detailsTask = std::move(task);
            details.reset();
        }
        searchReady.notify_one();
    }
    std::optional<ViewDetails> takeDetails(HWND view) {
        std::scoped_lock lock(searchMutex);
        if (view != detailsView) return {};
        return std::exchange(details, {});
    }
    void cancelSearch(HWND view) {
        std::scoped_lock lock(searchMutex);
        if (activeView != view) return;
        ++serial;
        clearDetails();
        request.reset();
        result.reset();
    }
    void forgetView(HWND view) {
        std::scoped_lock lock(searchMutex);
        if (playlistAppendView == view) playlistAppendView = nullptr;
        if (activeView != view) return;
        activeView = nullptr;
        ++serial;
        clearDetails();
        request.reset();
        result.reset();
    }
    void wakeMaintenance(bool refresh = false) {
        if (refresh) catalog.configure();
        {
            std::scoped_lock lock(maintenanceMutex);
            pendingMaintenance = true;
            refreshFavorites |= refresh;
            retryListens |= refresh;
        }
        maintenanceReady.notify_one();
        if (refresh) listenQueueReady.notify_one();
    }
    std::string maintenanceError(Id server) {
        std::scoped_lock lock(maintenanceMutex);
        const auto& status = serviceStatus[server];
        if (!status.playback.empty()) return status.playback;
        if (!status.listenSubmissionError.empty()) return status.listenSubmissionError;
        if (!status.favorites.empty()) return status.favorites;
        return status.downloads;
    }
    void playbackError(Id server, std::string message) {
        std::scoped_lock lock(maintenanceMutex);
        serviceStatus[server].playback = std::move(message);
    }
    void sample(Id startedKey = 0);
    void submitSelection(std::vector<BrowseLocation> targets, SelectionAction action, mlDropItemStruct drop = {});
    void finishSelectionJobs();
    void sendTrackRecords(const std::vector<Track>& tracks, SelectionAction action, mlDropItemStruct drop);
    void preparePlayback(const Track& track, const wchar_t* filename);
    void refreshInputs() {
        rememberInputs(enabledExtensions());
    }
    void rememberInputs(InputExtensions inputs) {
        std::scoped_lock lock(maintenanceMutex);
        extensions = std::move(inputs);
    }
    InputExtensions inputs() {
        std::scoped_lock lock(maintenanceMutex);
        return extensions;
    }
    Clock::time_point nextInputRefresh{};
    void finishPlayback();
    void updateLyrics(Id key);
    std::wstring playlistFile(const Track& track) {
        auto name = playback.playlistFile(track, !hostPlayer.unicode());
        artwork.stageCover(track);
        artwork.requestTrack(track.key);
        return name;
    }
    std::wstring displayedReference(Id key) {
        {
            std::scoped_lock lock(sidecarMutex);
            if (sidecarKey == key) return sidecarReference.wstring();
        }
        const auto index = hostPlayer.playlistIndex();
        if (index < 0) return {};
        const auto file = hostPlayer.playlistFile(index);
        return !file.empty() && playback.key(file) == key ? file : L"";
    }

    const UINT navigationChanged = RegisterWindowMessageW(L"ml_tangerinestream.navigationChanged");
    const UINT serverSoftwareChanged = RegisterWindowMessageW(L"ml_tangerinestream.serverSoftwareChanged");
    Store store;
    void recordSoftware(const Server& account, const std::string& softwareType) {
        if (store.rememberServerSoftware(account, softwareType))
            PostMessageW(plugin.hwndWinampParent, serverSoftwareChanged, 0, 0);
    }
    HttpClient http{[this](const Server& account, const std::string& type) { recordSoftware(account, type); }};
    CatalogSync catalog{store, http, [this] { PostMessageW(plugin.hwndWinampParent, navigationChanged, 0, 0); }};
    std::future<void> playlistVisibilitySave;
    std::future<std::string> sharingLink;
    std::future<PlaylistChoices> playlistChoices;
    std::future<std::string> playlistAppend;
    HWND playlistAppendView = nullptr;
    Playback playback;
    ArtworkLoader artwork;
    HostMetadataServices hostMetadata;
    AboutWindow about;
    JukeboxController jukebox;
    OrdinaryPlaylistWindow playlistEditor;
    std::map<Id, MissingTracksWindow> missingWindows;
    RadioRequests radioRequests;
    std::map<Id, ScanWindow> scanWindows;
    std::map<Id, ShareWindow> shareWindows;
    std::map<Id, UserAccessWindow> userWindows;
    std::map<Id, SavedQueueWindow> queueWindows;
    HWND activeView = nullptr;
    HWND settingsForm = nullptr;
    Id selectedServer = 0;
    // An empty set follows all configured servers, including accounts added later.
    std::set<Id> sourceServers;
    std::string sourceLibrary;
    bool includesServer(Id id) const { return sourceServers.empty() || sourceServers.count(id); }
    size_t sourceCount() const { return sourceServers.empty() ? serverBranches.size() : sourceServers.size(); }
    UINT_PTR sourceTarget = 0;
    BrowseKind sourceCategory = BrowseKind::albums;
    std::wstring sourceQuery;
    std::optional<std::pair<DWORD, DWORD>> sourceQuerySelection;
    UINT_PTR treeId = 0;
    std::map<UINT_PTR, Navigation> navigation;
    std::vector<ServerBranch> serverBranches;
    bool attached = false;
    std::string playbackTrackingError;

private:
    std::deque<SelectionJob> selectionJobs;
    std::atomic_bool stopping{false};
    std::thread browser, maintenance, listenWorker;
    std::mutex searchMutex, maintenanceMutex;
    std::condition_variable searchReady, maintenanceReady, listenQueueReady;
    std::uint64_t serial = 0;
    std::uint64_t detailsSerial = 0;
    HWND detailsView = nullptr;
    ViewTask detailsTask;
    std::optional<ViewDetails> details;
    void clearDetails() { ++detailsSerial; detailsView = nullptr; detailsTask = {}; details.reset(); }
    std::optional<Search> request;
    std::optional<SearchResult> result;
    bool pendingMaintenance = false, refreshFavorites = false, retryListens = false;
    std::map<Id, ServiceStatus> serviceStatus;
    InputExtensions extensions;
    std::mutex sidecarMutex;
    Id sidecarKey = 0;
    std::filesystem::path sidecarReference;
    std::filesystem::path lyricsFile;
    Playing playing;
    bool sampling = false;
    std::deque<std::pair<Track, std::int64_t>> unsavedListens;

    void browse();
    void maintain();
    void submitPendingListens();
    void saveNewListens();
    void stop() {
        {
            std::scoped_lock lock(searchMutex, maintenanceMutex);
            stopping = true;
        }
        searchReady.notify_all();
        maintenanceReady.notify_all();
        listenQueueReady.notify_all();
        if (browser.joinable()) browser.join();
        if (maintenance.joinable()) maintenance.join();
        if (listenWorker.joinable()) listenWorker.join();
    }
};

std::unique_ptr<App> app;
std::filesystem::path separateProfile;
std::wstring recoveryReason;
UINT_PTR recoveryRoot = 0;
HWND recoveryView = nullptr;
std::shared_mutex inputMutex;
App* inputProfile = nullptr;

void App::finishPlayback() {
    std::scoped_lock lock(sidecarMutex);
    if (!lyricsFile.empty()) {
        std::error_code error;
        std::filesystem::remove(lyricsFile, error);
        lyricsFile.clear();
    }
    sidecarReference.clear();
    sidecarKey = 0;
    store.activeCover(0);
}

void App::preparePlayback(const Track& track, const wchar_t* filename) {
    finishPlayback();
    store.activeCover(track.key);
    if (std::wstring_view(filename).find(L"://") == std::wstring_view::npos) {
        std::scoped_lock lock(sidecarMutex);
        sidecarKey = track.key;
        sidecarReference = filename;
    }
    artwork.stageCover(track);
    updateLyrics(track.key);
    artwork.requestTrack(track.key, true);
}

void App::updateLyrics(Id key) {
    std::scoped_lock lock(sidecarMutex);
    if (sidecarKey != key || sidecarReference.empty()) return;
    auto lyrics = store.lyrics(key);
    if (!lyrics) return;
    if (lyrics->plain.empty()) {
        if (!lyricsFile.empty() && DeleteFileW(lyricsFile.c_str())) lyricsFile.clear();
        return;
    }
    auto path = sidecarReference;
    path.replace_extension(L".txt");
    auto temporary = path;
    temporary += L".tmp";
    std::ofstream output(temporary, std::ios::binary | std::ios::trunc);
    output << "\xef\xbb\xbf" << lyrics->plain;
    output.close();
    if (output && MoveFileExW(temporary.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING))
        lyricsFile = std::move(path);
    else DeleteFileW(temporary.c_str());
}

std::atomic_bool closingInput{false};

int inputQuery(InputRequest request, const wchar_t* filename, const wchar_t* field,
               wchar_t* dest, size_t capacity, HANDLE* lease, SourceAttempts* attempts) {
    // Host IPC can reenter. Snapshot enabled decoders on the host thread before borrowing the profile.
    auto inputs = request == InputRequest::begin ? enabledExtensions() : InputExtensions{};
    std::shared_lock lock(inputMutex);
    auto* owner = inputProfile;
    if (!owner || !filename) return 0;
    auto id = owner->playback.key(filename);
    if (!id) return 0;
    if (request == InputRequest::recognize) {
        auto track = owner->store.track(id);
        if (!track.key) return 0;
        owner->artwork.stageCover(track);
        return 1;
    }
    if (request == InputRequest::ended) { owner->finishPlayback(); return 1; }
    if (!dest || !capacity) return 0;
    auto track = owner->store.track(id);
    if (!track.key) return 0;
    std::wstring value;
    if (request == InputRequest::metadata) {
        auto tag = trackMetadata(owner->store, owner->artwork, track, field);
        if (!tag) return 0;
        value = wide(*tag);
    } else if ((request == InputRequest::begin || request == InputRequest::fetch) && lease && attempts) {
        *lease = INVALID_HANDLE_VALUE;
        attempts->temporary = false;
        std::filesystem::path file;
        if (request == InputRequest::begin) {
            owner->rememberInputs(std::move(inputs));
            owner->playbackError(track.server, {});
            owner->preparePlayback(track, filename);
            *lease = owner->store.openCached(id, file);
            if (*lease != INVALID_HANDLE_VALUE) {
                if (track.cachedFormat.empty()) attempts->excluded |= originalSource;
                owner->store.touch(id);
            } else if (owner->store.networkAvailable(track.server)) {
                return downloadNeeded;
            } else {
                owner->playbackError(track.server, "Playback: No playable cached copy is available offline.");
                return unavailable;
            }
        } else {
            auto cancelled = [&] { return closingInput || WaitForSingleObject(attempts->cancel, 0) != WAIT_TIMEOUT; };
            try {
                const auto profile = owner->store.server(track.server);
                *lease = prepareAudio(owner->store, owner->http, track, profile, owner->inputs(),
                                     attempts->excluded, cancelled, file, attempts->temporary, attempts->progress);
            } catch (const std::exception& error) {
                if (!cancelled()) owner->playbackError(track.server, std::string("Playback: ") + error.what());
                return unavailable;
            }
        }
        if (file.native().size() >= capacity) {
            CloseHandle(*lease);
            *lease = INVALID_HANDLE_VALUE;
            if (attempts->temporary) DeleteFileW(file.c_str());
            return unavailable;
        }
        std::copy_n(file.c_str(), file.native().size() + 1, dest);
        return fileReady;
    } else return 0;
    lstrcpynW(dest, value.c_str(), static_cast<int>(std::min<size_t>(capacity, INT_MAX)));
    return 1;
}

void App::submitSelection(std::vector<BrowseLocation> targets, SelectionAction action, mlDropItemStruct drop) {
    auto resolve = [this, targets = std::move(targets), action] {
        std::vector<Track> result;
        const auto offlineTracks = action == SelectionAction::pin || action == SelectionAction::unpin
            ? OfflineTracks::all : OfflineTracks::downloaded;
        for (const auto& target : targets) {
            auto tracks = resolveCollectionTracks(store, http, target, offlineTracks);
            std::move(tracks.begin(), tracks.end(), std::back_inserter(result));
        }
        return result;
    };
    auto target = action == SelectionAction::drop ? WindowFromPoint(drop.p) : nullptr;
    selectionJobs.push_back({action, drop, target, std::async(std::launch::async, std::move(resolve))});
}

void App::finishSelectionJobs() {
    while (!selectionJobs.empty() && selectionJobs.front().tracks.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
        auto job = std::move(selectionJobs.front());
        selectionJobs.pop_front();
        if (job.action == SelectionAction::drop && (!IsWindow(job.target) || WindowFromPoint(job.drop.p) != job.target)) continue;
        try {
            auto tracks = job.tracks.get();
            if (!tracks.empty() && (job.action == SelectionAction::pin || job.action == SelectionAction::unpin)) {
                store.pin(tracks, job.action == SelectionAction::pin);
                wakeMaintenance();
            } else sendTrackRecords(tracks, job.action, job.drop);
        } catch (const std::exception& error) {
            MessageBoxW(activeView, wide(error.what()).c_str(), pluginName, MB_ICONERROR);
        }
    }
}

void App::sendTrackRecords(const std::vector<Track>& tracks, SelectionAction action, mlDropItemStruct drop) {
    if (tracks.empty()) {
        MessageBoxW(activeView, L"No tracks from the selected items are available.", pluginName, MB_OK);
        return;
    }
    struct Tags { std::wstring url, title, artist, album; };
    std::vector<Tags> tags;
    tags.reserve(tracks.size());
    std::vector<itemRecordW> records;
    records.reserve(tracks.size());
    for (size_t i = 0; i < tracks.size(); ++i) {
        const auto& t = tracks[i];
        if (t.metadata.missing && !t.bytes) continue;
        tags.push_back({playlistFile(t), wide(t.title), wide(t.artist), wide(t.album)});
        auto& tag = tags.back();
        auto& record = records.emplace_back();
        record.filename = tag.url.data();
        record.title = tag.title.data();
        record.artist = tag.artist.data();
        record.album = tag.album.data();
        record.length = t.duration;
        record.track = t.playingTrack();
        record.disc = t.playingDisc();
        record.year = t.year;
    }
    const int count = static_cast<int>(records.size());
    if (!count) return;
    itemRecordListW list{records.data(), count, count};
    hostLibrary.sendTracks(list, action == SelectionAction::enqueue, action == SelectionAction::drop ? &drop : nullptr);
}

void App::browse() {
    for (;;) {
        Search search;
        {
            std::unique_lock lock(searchMutex);
            searchReady.wait(lock, [this] { return stopping || detailsTask || request.has_value(); });
            if (stopping) return;
            if (detailsTask) {
                const auto generation = detailsSerial;
                auto task = std::exchange(detailsTask, {});
                lock.unlock();
                ViewDetails ready;
                try {
                    ready = task([&] {
                        std::scoped_lock guard(searchMutex);
                        return stopping || detailsSerial != generation;
                    });
                } catch (const std::exception& e) { ready.error = e.what(); }
                lock.lock();
                if (!stopping && detailsSerial == generation) {
                    details = std::move(ready);
                    PostMessageW(detailsView, detailsReady, 0, 0);
                }
                continue;
            }
            search = std::move(*request);
            request.reset();
        }
#ifdef TANGERINE_DEBUG_TIMING
        const auto started = Clock::now();
#endif
        SearchResult rows;
        try {
            rows = search.read([&] {
                std::scoped_lock lock(searchMutex);
                return stopping || serial != search.serial;
            });
        } catch (const std::exception& e) { rows.error = e.what(); }
        rows.view = search.view;
#ifdef TANGERINE_DEBUG_TIMING
        rows.seconds = std::chrono::duration<double>(Clock::now() - started).count();
#endif
        std::scoped_lock lock(searchMutex);
        if (!stopping && serial == search.serial) {
            result = std::move(rows);
            PostMessageW(search.view, viewReady, 0, 0);
        }
    }
}

void App::maintain() {
    using namespace std::chrono;
    std::map<Id, std::pair<std::uint64_t, std::uint64_t>> pinnedRevisions;
    std::map<Id, Clock::time_point> retryPins;
    for (;;) {
        {
            std::unique_lock lock(maintenanceMutex);
            maintenanceReady.wait_for(lock, seconds(5), [this] { return stopping || pendingMaintenance; });
            if (stopping) return;
            pendingMaintenance = false;
            if (refreshFavorites) { pinnedRevisions.clear(); retryPins.clear(); }
            refreshFavorites = false;
        }
        std::vector<Server> profiles;
        try {
            profiles = store.servers();
            store.expireLibraries(nowMs());
            store.trim();
        } catch (...) {}
        for (const auto& profile : profiles) {
            if (stopping) return;
            std::unique_ptr<ServerApi> api;
            auto connection = [&]() -> ServerApi& {
                if (!api) api = http.connect(store.server(profile.id));
                return *api;
            };
            if (store.connectionRetryDue(profile.id)) {
                try {
                    connection().ping();
                    store.connectionRestored(profile.id);
                } catch (const ConnectionError&) {
                    store.connectionFailed(profile.id);
                } catch (const std::exception&) {
                    // A reachable server can reject the profile and let the browser surface the error.
                    store.connectionRestored(profile.id);
                }
            }
            if (!store.networkAvailable(profile.id)) continue;
            const BrowseLocation favorites{BrowseKind::favorites, {}, {}, profile.id};
            const BrowseLocation tracks{BrowseKind::tracks, {}, {}, profile.id};
            if (profile.cacheFavorites && Clock::now() >= retryPins[profile.id]) {
                const auto revision = std::make_pair(catalog.state(profile.id, favorites).revision,
                                                     catalog.state(profile.id, tracks).revision);
                auto previous = pinnedRevisions.find(profile.id);
                if ((previous == pinnedRevisions.end() || previous->second != revision) &&
                    store.hasBrowseList(profile.id, favorites) && store.hasBrowseList(profile.id, tracks)) {
                    std::string failure;
                    try {
                        auto songs = resolveCollectionTracks(store, http, favorites, OfflineTracks::all);
                        if (store.networkAvailable(profile.id)) {
                            store.syncFavorites(profile.id, songs);
                            pinnedRevisions[profile.id] = revision;
                        }
                    } catch (const std::exception& error) {
                        failure = std::string("Favorite sync: ") + error.what();
                        retryPins[profile.id] = Clock::now() + seconds(30);
                    }
                    std::scoped_lock lock(maintenanceMutex);
                    serviceStatus[profile.id].favorites = std::move(failure);
                }
            }
            std::string failure;
            try {
                const bool upgrade = profile.cacheFavorites && profile.upgradeFavorites && !meteredInternet();
                const auto enabled = inputs();
                for (const auto& track : store.pendingPins(profile.id, upgrade, enabled)) {
                    if (stopping) return;
                    if (!store.networkAvailable(profile.id)) break;
                    try {
                        downloadAudio(store, http, track, profile, connection(), meteredInternet(), stopping, enabled);
                        artwork.requestTrack(track.key);
                    } catch (const std::exception& error) {
                        if (dynamic_cast<const ConnectionError*>(&error)) store.connectionFailed(profile.id);
                        store.postponePin(track.key);
                        failure = std::string("Cache download: ") + error.what();
                        break;
                    }
                }
            } catch (const std::exception& error) {
                failure = error.what();
            }
            std::scoped_lock lock(maintenanceMutex);
            serviceStatus[profile.id].downloads = std::move(failure);
        }
        // Give pending downloads priority and check at most one account per maintenance pass.
        for (const auto& profile : profiles) {
            if (stopping) return;
            const auto now = nowMs();
            if (profile.nextSoftwareCheckMs > now && profile.nextSoftwareCheckMs <= now + metadataRecheckInterval.count()) continue;
            if (!store.networkAvailable(profile.id)) continue;
            try {
                const auto account = store.server(profile.id);
                store.scheduleSoftwareCheck(account, now + duration_cast<milliseconds>(hours(6)).count());
                recordSoftware(account, http.connect(account)->querySoftwareType());
                store.scheduleSoftwareCheck(account, now + metadataRecheckInterval.count());
            } catch (const Error&) {} // Keep the last verified icon during a failed check.
            break;
        }
    }
}

void App::submitPendingListens() {
    using namespace std::chrono;
    std::map<Id, Clock::time_point> retryAfter;
    for (;;) {
        {
            std::unique_lock lock(maintenanceMutex);
            listenQueueReady.wait_for(lock, seconds(15), [this] { return stopping || retryListens; });
            if (stopping) return;
            if (retryListens) retryAfter.clear();
            retryListens = false;
        }
        std::vector<Server> profiles;
        try { profiles = store.servers(); } catch (...) {}
        for (const auto& profile : profiles) {
            if (stopping) return;
            if (!store.networkAvailable(profile.id)) continue;
            if (Clock::now() < retryAfter[profile.id]) continue;
            std::string failure;
            try {
                std::unique_ptr<ServerApi> api;
                // Give each server a turn even when another has a large backlog.
                for (int i = 0; i < 4 && !stopping; ++i) {
                    if (!store.networkAvailable(profile.id)) break;
                    auto batch = store.nextListenBatch(profile.id);
                    if (batch.empty()) break;
                    if (!api) api = http.connect(store.server(profile.id));
                    api->submitListens(batch);
                    store.acknowledgeListens(batch);
                }
            } catch (const std::exception& error) {
                if (dynamic_cast<const ConnectionError*>(&error)) store.connectionFailed(profile.id);
                failure = std::string("Could not submit listens: ") + error.what();
                retryAfter[profile.id] = Clock::now() + seconds(30);
            }
            std::scoped_lock lock(maintenanceMutex);
            serviceStatus[profile.id].listenSubmissionError = std::move(failure);
        }
    }
}

void App::saveNewListens() {
    while (!unsavedListens.empty()) {
        try {
            const auto& [track, listenedAtMs] = unsavedListens.front();
            store.enqueueListen(track, listenedAtMs);
            unsavedListens.pop_front();
            playbackTrackingError.clear();
        } catch (const std::exception& error) {
            playbackTrackingError = error.what();
            return;
        }
    }
}

void App::sample(Id startedKey) {
    if (sampling) return;
    struct Reset { bool& flag; ~Reset() { flag = false; } } reset{sampling};
    sampling = true;
    saveNewListens();
    const auto state = hostPlayer.playbackState();
    const auto index = hostPlayer.playlistIndex();
    const auto output = hostPlayer.playbackPositionMs();
    const auto filename = hostPlayer.playlistFile(index);
    const auto key = startedKey ? startedKey : (!filename.empty() ? playback.key(filename) : 0);
    const auto now = Clock::now();
    if (!state || !key) {
        playing = {};
        return;
    }
    const auto delta = std::int64_t(output) - playing.outputPosition;
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(now - playing.sampled).count();
    const bool changed = startedKey || key != playing.track.key || index != playing.playlistPosition;
    // The fallback detects a natural repeat if the host did not send the wide playback notification.
    const bool repeated = playing.track.duration > 0 && output < 1000 && delta < -1000 &&
        std::int64_t(playing.outputPosition) >= std::int64_t(playing.track.duration) * 1000 - 1500;
    if (changed || repeated) {
        playing = {};
        playing.track = store.track(key);
        artwork.requestTrack(key, true);
        playing.playlistPosition = index;
        playing.started = nowMs() - std::max(0, output);
    } else if (playing.state == 1 && output >= 0 && delta > 0 && delta <= elapsed + 750) {
        playing.listened += std::min<std::int64_t>(delta, elapsed);
    }
    playing.state = state;
    playing.outputPosition = std::max(0, output);
    playing.sampled = now;
    constexpr std::int64_t fourMinutes = 240'000;
    auto threshold = playing.track.duration > 0 ?
        std::min(fourMinutes, std::int64_t(playing.track.duration) * 500) : fourMinutes;
    if (playing.track.key && !playing.listenQueued && playing.listened >= threshold) {
        unsavedListens.emplace_back(playing.track, playing.started);
        playing.listenQueued = true;
        saveNewListens();
    }
}

Track hostTrack(const wchar_t* url) {
    auto key = url ? app->playback.key(url) : 0;
    return key ? app->store.track(key) : Track{};
}

void copyMetadata(wchar_t* output, size_t capacity, const std::string& value) {
    if (output && capacity) lstrcpynW(output, wide(value).c_str(),
                                       static_cast<int>(std::min<size_t>(capacity, INT_MAX)));
}

void copyMetadata(char* output, size_t capacity, const std::string& value) {
    if (!output || !capacity) return;
    const auto text = wide(value);
    const auto bytes = WideCharToMultiByte(CP_ACP, 0, text.c_str(), -1, nullptr, 0, nullptr, nullptr);
    if (bytes <= 0) { *output = 0; return; }
    std::string local(bytes, '\0');
    WideCharToMultiByte(CP_ACP, 0, text.c_str(), -1, local.data(), bytes, nullptr, nullptr);
    lstrcpynA(output, local.c_str(), static_cast<int>(std::min<size_t>(capacity, INT_MAX)));
}

bool supplyMetadata(LPARAM command, WPARAM data) {
    if (data <= 1) return false;
    if (command == IPC_HOOK_TITLESW || command == IPC_HOOK_TITLES) {
        if (command == IPC_HOOK_TITLESW) {
            auto& info = *reinterpret_cast<waHookTitleStructW*>(data);
            auto track = hostTrack(info.filename);
            if (!track.key) return false;
            copyMetadata(info.title, 2048, playlistTitle(track));
            info.length = track.duration ? track.duration : -1;
        } else {
            auto& info = *reinterpret_cast<waHookTitleStruct*>(data);
            auto track = hostTrack(info.filename ? wide(info.filename).c_str() : nullptr);
            if (!track.key) return false;
            copyMetadata(info.title, 2048, playlistTitle(track));
            info.length = track.duration ? track.duration : -1;
        }
        return true;
    }
    if (command == IPC_GET_BASIC_FILE_INFOW) {
        auto& info = *reinterpret_cast<basicFileInfoStructW*>(data);
        auto track = hostTrack(info.filename);
        if (!track.key) return false;
        if (info.titlelen > 0) copyMetadata(info.title, info.titlelen, playlistTitle(track));
        info.length = track.duration ? track.duration : -1;
        return true;
    }
    if (command == IPC_GET_EXTENDED_FILE_INFOW || command == IPC_GET_EXTENDED_FILE_INFOW_HOOKABLE) {
        const auto& info = *reinterpret_cast<const extendedFileInfoStructW*>(data);
        auto track = hostTrack(info.filename);
        if (track.key) {
            if (auto value = trackMetadata(app->store, app->artwork, track, info.metadata)) {
                copyMetadata(info.ret, info.retlen, *value);
                return true;
            }
        }
    }
    if (command == IPC_GET_EXTENDED_FILE_INFO || command == IPC_GET_EXTENDED_FILE_INFO_HOOKABLE) {
        const auto& info = *reinterpret_cast<const extendedFileInfoStruct*>(data);
        auto track = hostTrack(info.filename ? wide(info.filename).c_str() : nullptr);
        if (track.key) {
            auto field = info.metadata ? wide(info.metadata) : std::wstring{};
            if (auto value = trackMetadata(app->store, app->artwork, track, field.c_str())) {
                copyMetadata(info.ret, info.retlen, *value);
                return true;
            }
        }
    }
    return false;
}

void refreshNavigation();
void selectSources(BrowseKind category, std::set<Id> servers, Id preferred = 0, std::string library = {});
constexpr UINT allServersCommand = 2000;
std::wstring literalCaption(std::wstring label) {
    for (size_t pos = 0; (pos = label.find(L'&', pos)) != label.npos; pos += 2) label.insert(pos, 1, L'&');
    return label;
}
constexpr int sortCommand = 1500;
constexpr int directionCommand = 1499;
constexpr int inputLayoutCommand = 1650;
constexpr const char* inputLayouts[] = {"automatic", "traditional", "touch"};
constexpr int coverSizeCommand = 1600;
constexpr int coverSizes[] = {0, 100, 200, 300, 400, 600}; // 0 follows display DPI.

LRESULT CALLBACK playerProc(HWND hwnd, UINT msg, WPARAM w, LPARAM l, UINT_PTR, DWORD_PTR) {
    if (app && msg && msg == aboutMessage()) {
        try { app->about.open(hwnd, plugin.hwndLibraryParent, plugin.hDllInstance, hostLibrary); }
        catch (const std::exception& error) { showError(plugin.hwndLibraryParent, error); }
        return TRUE;
    }
    if (app && app->activeView && (msg == WM_DEVICECHANGE || msg == WM_SETTINGCHANGE))
        PostMessageW(app->activeView, inputDevicesChanged, 0, 0);
    if (app && msg && (msg == app->navigationChanged || msg == app->serverSoftwareChanged)) {
        try {
            if (msg == app->navigationChanged) { refreshNavigation(); refreshJumpSources(); }
            if (msg == app->serverSoftwareChanged) {
                app->catalog.configure();
                if (app->settingsForm) SendMessageW(app->settingsForm, msg, 0, 0);
            }
            if (app->activeView && (msg == app->navigationChanged || app->sourceCategory == BrowseKind::radio))
                SendMessageW(app->activeView, profilesChanged, 0, 0);
        } catch (const std::exception& error) { showError(plugin.hwndLibraryParent, error); }
        return 0;
    }
    if (app && msg == WM_WA_IPC) {
        try { if (supplyMetadata(l, w)) return TRUE; } catch (const std::exception&) {}
    }
    if (app && msg && (msg == app->artwork.coverReadyMessage || msg == app->artwork.lyricsReadyMessage)) {
        try {
            auto key = static_cast<Id>((std::uint64_t(static_cast<DWORD>(l)) << 32) | static_cast<DWORD>(w));
            auto filename = app->displayedReference(key);
            if (!filename.empty()) {
                if (msg == app->artwork.coverReadyMessage) {
                    app->hostMetadata.artworkChanged(filename.c_str());
                } else {
                    app->updateLyrics(key);
                }
                hostPlayer.metadataChanged(filename.c_str());
            }
        } catch (const std::exception&) {}
        return 0;
    }
    if (app && ((msg == WM_TIMER && w == playbackTimer) ||
                (msg == WM_WA_IPC && l == IPC_PLAYING_FILEW && w > 1))) {
        try {
            if (msg == WM_TIMER) {
                if (Clock::now() >= app->nextInputRefresh) {
                    app->nextInputRefresh = Clock::now() + std::chrono::seconds(30);
                    app->refreshInputs();
                }
                if (app->playlistVisibilitySave.valid() &&
                    app->playlistVisibilitySave.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
                    try { app->playlistVisibilitySave.get(); }
                    catch (const std::exception& error) { showError(plugin.hwndLibraryParent, error); }
                }
                refreshJumpCatalog(app->catalog);
                if (app->playlistAppend.valid() && app->playlistAppend.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
                    try {
                        auto status = app->playlistAppend.get();
                        if (app->activeView && app->activeView == app->playlistAppendView)
                            SendMessageW(app->activeView, playlistEditFinished, 0, reinterpret_cast<LPARAM>(&status));
                    } catch (const std::exception& error) { showError(plugin.hwndLibraryParent, error); }
                    app->playlistAppendView = nullptr;
                }
                app->finishSelectionJobs();
                if (app->sharingLink.valid() &&
                    app->sharingLink.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
                    try {
                        auto link = wide(app->sharingLink.get());
                        if (showDialogForm(plugin.hwndLibraryParent, IDD_SHARING_LINK,
                            {plugin.hDllInstance, IDD_SHARING_LINK_FORM, sharingLinkForm,
                             reinterpret_cast<LPARAM>(link.c_str())}) == -1)
                            MessageBoxW(plugin.hwndLibraryParent, link.c_str(), L"Sharing link", MB_OK);
                    } catch (const std::exception& error) { showError(plugin.hwndLibraryParent, error); }
                }
            }
            auto key = msg == WM_WA_IPC ? app->playback.key(reinterpret_cast<const wchar_t*>(w)) : 0;
            app->sample(key);
        } catch (const std::exception& error) { app->playbackTrackingError = error.what(); }
    }
    return DefSubclassProc(hwnd, msg, w, l);
}

struct FormatChoice { const char* key; const wchar_t* label; };
constexpr FormatChoice formats[] = {
    {"auto", L"Automatic"}, {"raw", L"Original"}, {"mp3", L"MP3"}, {"opus", L"Opus"},
    {"aac", L"AAC"}, {"vorbis", L"Vorbis"}, {"flac", L"FLAC"}, {"wav", L"WAV"}
};

struct Settings {
    std::vector<Server> profiles;
    size_t selected;
    int budget;
    bool sharedRoot;
    InputExtensions inputs;
    bool loadingForm = false;
    std::map<Id, Server> savedAccounts{};
    std::vector<Id> removed{};
    std::future<std::vector<Server>> saving{};
    size_t savedSelection = 0;
    HostLibrary::SkinDialogMessage skinDialogMessage = nullptr;
    std::map<std::pair<int, COLORREF>, int> serverImages{};

    std::optional<LibraryPreferences> importedLibrary{};

    static bool emptyDraft(const Server& s) {
        return !s.id && s.name.empty() && s.url.empty() && s.user.empty() && s.password.empty();
    }

    void mergeBackup(ConnectionBackup backup) {
        // Work on a copy so a failed or cancelled import leaves the editor intact.
        auto merged = profiles;
        merged.erase(std::remove_if(merged.begin(), merged.end(), emptyDraft), merged.end());
        auto first = merged.size();
        for (auto& incoming : backup.servers) {
            auto match = std::find_if(merged.begin(), merged.end(), [&](const Server& local) {
                return local.user == incoming.user && sameServerEndpoint(local.url, incoming.url, false);
            });
            const size_t index = static_cast<size_t>(match - merged.begin());
            if (match == merged.end()) merged.push_back(std::move(incoming));
            else {
                incoming.id = match->id;
                if (incoming.password.empty()) incoming.password = std::move(match->password);
                *match = std::move(incoming);
            }
            first = std::min(first, index);
        }
        profiles.swap(merged);
        selected = first < profiles.size() ? first : 0;
        budget = backup.rollingMiB;
        sharedRoot = backup.sharedRoot;
        importedLibrary = std::move(backup.library);
    }

    bool sameAccount(Id id, const std::string& url, const std::string& user) const {
        if (!id) return false;
        const auto& saved = savedAccounts.at(id);
        return saved.user == user && sameServerEndpoint(saved.url, url);
    }

    static Settings load() {
        Settings settings{app->store.servers(), 0, app->store.rollingMiB(), app->store.sharedRoot(), app->inputs()};
        for (const auto& s : settings.profiles) settings.savedAccounts.emplace(s.id, s);
        return settings;
    }

    void readCacheBudget(HWND hwnd) {
        BOOL valid = FALSE;
        const UINT size = GetDlgItemInt(hwnd, IDC_BUDGET, &valid, FALSE);
        if (!valid || size > 1'048'576) throw Error("Enter a rolling cache size from 0 to 1048576 MiB.");
        budget = static_cast<int>(size);
    }

    ConnectionBackup backup(bool passwords) const {
        ConnectionBackup backup;
        backup.rollingMiB = budget;
        backup.sharedRoot = sharedRoot;
        backup.library = importedLibrary ? *importedLibrary : app->store.libraryPreferences();
        for (auto s : profiles) {
            if (Settings::emptyDraft(s)) continue;
            s.url = normalizeUrl(s.url);
            if (s.user.empty()) throw Error("Enter a username before exporting this server.");
            for (const auto& other : backup.servers)
                if (s.user == other.user && sameServerEndpoint(s.url, other.url, false))
                    throw Error("This server and username occur twice in the settings.");
            s.fillMissingName();
            if (passwords && s.password.empty()) {
                if (!sameAccount(s.id, s.url, s.user))
                    throw Error("Enter the new account password before exporting a protected backup.");
                const auto saved = app->store.server(s.id);
                if (saved.user != s.user || !sameServerEndpoint(saved.url, s.url))
                    throw Error("This account changed. Reopen settings before exporting its password.");
                s.password = saved.password;
            }
            if (!passwords) s.password.clear();
            backup.servers.push_back(std::move(s));
        }
        return backup;
    }

    int serverImage(HWND list, int row) {
        const auto& profile = profiles[row];
        const auto saved = savedAccounts.find(profile.id);
        const bool verifiedAddress = saved != savedAccounts.end() && saved->second.user == profile.user &&
            sameServerEndpoint(saved->second.url, profile.url, false);
        const int resource = verifiedAddress ? serverIconResource(saved->second.softwareType) : IDB_NAV_SERVER;
        const auto key = std::make_pair(resource, hostLibrary.listTextColor(list, row));
        auto found = serverImages.find(key);
        if (found != serverImages.end()) return found->second;
        auto images = ListView_GetImageList(list, LVSIL_SMALL);
        int width, height;
        if (!images || !ImageList_GetIconSize(images, &width, &height)) return I_IMAGENONE;
        auto bitmap = tintedResourceIcon(plugin.hDllInstance, resource, width, key.second);
        if (!bitmap) return I_IMAGENONE;
        const int index = ImageList_Add(images, bitmap, nullptr);
        DeleteObject(bitmap);
        if (index >= 0) serverImages.emplace(key, index);
        return index;
    }

    void passwordHint(HWND hwnd) const {
        const bool keep = selected < profiles.size() &&
            sameAccount(profiles[selected].id, getText(hwnd, IDC_URL), getText(hwnd, IDC_USERNAME));
        SendDlgItemMessageW(hwnd, IDC_PASSWORD, EM_SETCUEBANNER, FALSE,
            reinterpret_cast<LPARAM>(keep ? L"Leave blank to keep saved password" : L""));
        const bool replacing = selected < profiles.size() && profiles[selected].id && !keep;
        const wchar_t* note = L"";
        if (replacing || !removed.empty()) note = L"Cached music and pending listens stay with their account.";
        else if (importedLibrary) note = !keep && selected < profiles.size() && profiles[selected].password.empty()
            ? L"Enter the password for this imported account." : L"Review the imported settings, then choose Save.";
        else if (profiles.empty()) note = L"Choose Add server to connect a library.";
        SetDlgItemTextW(hwnd, IDC_ACCOUNT_NOTE, note);
    }

    void displayQuality(HWND hwnd, int format, int rate, const StreamQuality& quality) const {
        auto box = GetDlgItem(hwnd, format);
        SendMessageW(box, CB_RESETCONTENT, 0, 0);
        for (const auto& f : formats) {
            const bool available = !strcmp(f.key, "auto") || !strcmp(f.key, "raw") || acceptsCodec(inputs, f.key);
            if (!available && quality.format != f.key) continue;
            std::wstring label = f.label;
            if (!available) label += L" (unavailable)";
            const auto index = SendMessageW(box, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(label.c_str()));
            if (index < 0) continue;
            SendMessageW(box, CB_SETITEMDATA, index, &f - formats);
            if (quality.format == f.key) SendMessageW(box, CB_SETCURSEL, index, 0);
        }
        SetDlgItemInt(hwnd, rate, quality.kbps, FALSE);
    }

    static StreamQuality readQuality(HWND hwnd, int format, int rate) {
        const auto selected = SendDlgItemMessageW(hwnd, format, CB_GETCURSEL, 0, 0);
        const auto index = SendDlgItemMessageW(hwnd, format, CB_GETITEMDATA, selected, 0);
        return {formats[index >= 0 && static_cast<size_t>(index) < std::size(formats) ? index : 0].key,
                static_cast<int>(GetDlgItemInt(hwnd, rate, nullptr, FALSE))};
    }

    static void enableQualityFields(HWND hwnd) {
        EnableWindow(GetDlgItem(hwnd, IDC_UNMETERED_RATE),
                     readQuality(hwnd, IDC_UNMETERED_FORMAT, IDC_UNMETERED_RATE).format != "raw");
        EnableWindow(GetDlgItem(hwnd, IDC_METERED_RATE),
                     readQuality(hwnd, IDC_METERED_FORMAT, IDC_METERED_RATE).format != "raw");
        EnableWindow(GetDlgItem(hwnd, IDC_UPGRADE_FAVORITES), IsDlgButtonChecked(hwnd, IDC_FAVORITES) == BST_CHECKED);
    }

    void read(HWND hwnd) {
        if (profiles.empty()) return;
        auto& s = profiles.at(selected);
        s.name = getText(hwnd, IDC_NAME);
        s.url = getText(hwnd, IDC_URL);
        s.user = getText(hwnd, IDC_USERNAME);
        s.password = getText(hwnd, IDC_PASSWORD);
        s.cacheFavorites = IsDlgButtonChecked(hwnd, IDC_FAVORITES) == BST_CHECKED;
        s.upgradeFavorites = IsDlgButtonChecked(hwnd, IDC_UPGRADE_FAVORITES) == BST_CHECKED;
        s.unmetered = readQuality(hwnd, IDC_UNMETERED_FORMAT, IDC_UNMETERED_RATE);
        s.metered = readQuality(hwnd, IDC_METERED_FORMAT, IDC_METERED_RATE);
    }

    void select(HWND hwnd, size_t index) {
        loadingForm = true;
        selected = index;
        auto list = GetDlgItem(hwnd, IDC_SERVERS);
        while (ListView_GetItemCount(list) > static_cast<int>(profiles.size()))
            ListView_DeleteItem(list, ListView_GetItemCount(list) - 1);
        for (size_t i = 0; i < profiles.size(); ++i) {
            const auto& profile = profiles[i];
            auto label = wide(profile.name.empty() ? (profile.url.empty() ? "New server" : profile.url) : profile.name);
            LVITEMW row{};
            row.mask = LVIF_TEXT | LVIF_IMAGE;
            row.iImage = I_IMAGECALLBACK;
            row.iItem = static_cast<int>(i);
            row.pszText = label.data();
            if (row.iItem == ListView_GetItemCount(list)) ListView_InsertItem(list, &row);
            else ListView_SetItem(list, &row);
        }
        ListView_SetColumnWidth(list, 0, listViewportWidth(list));
        const bool hasProfile = !profiles.empty();
        if (hasProfile) {
            ListView_SetItemState(list, static_cast<int>(index), LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
            ListView_EnsureVisible(list, static_cast<int>(index), FALSE);
        }
        const Server blank{};
        const auto& s = hasProfile ? profiles.at(index) : blank;
        SetDlgItemTextW(hwnd, IDC_NAME, wide(s.name).c_str());
        SetDlgItemTextW(hwnd, IDC_URL, wide(s.url).c_str());
        SetDlgItemTextW(hwnd, IDC_USERNAME, wide(s.user).c_str());
        SetDlgItemTextW(hwnd, IDC_PASSWORD, wide(s.password).c_str());
        passwordHint(hwnd);
        CheckDlgButton(hwnd, IDC_FAVORITES, s.cacheFavorites ? BST_CHECKED : BST_UNCHECKED);
        CheckDlgButton(hwnd, IDC_UPGRADE_FAVORITES, s.upgradeFavorites ? BST_CHECKED : BST_UNCHECKED);
        displayQuality(hwnd, IDC_UNMETERED_FORMAT, IDC_UNMETERED_RATE, s.unmetered);
        displayQuality(hwnd, IDC_METERED_FORMAT, IDC_METERED_RATE, s.metered);
        enableQualityFields(hwnd);
        for (int id : {IDC_NAME, IDC_URL, IDC_USERNAME, IDC_PASSWORD, IDC_FAVORITES,
                       IDC_METERED_FORMAT, IDC_UNMETERED_FORMAT, IDC_REMOVE_SERVER})
            EnableWindow(GetDlgItem(hwnd, id), hasProfile);
        if (!hasProfile)
            for (int id : {IDC_METERED_RATE, IDC_UNMETERED_RATE, IDC_UPGRADE_FAVORITES})
                EnableWindow(GetDlgItem(hwnd, id), FALSE);
        loadingForm = false;
        CheckDlgButton(hwnd, IDC_SHARED_ROOT, sharedRoot ? BST_CHECKED : BST_UNCHECKED);
    }
};

INT_PTR CALLBACK settingsFormProc(HWND hwnd, UINT msg, WPARAM w, LPARAM l) {
    auto settings = reinterpret_cast<Settings*>(GetWindowLongPtrW(hwnd, DWLP_USER));
    if (msg == WM_INITDIALOG) {
        settings = reinterpret_cast<Settings*>(l);
        SetWindowLongPtrW(hwnd, DWLP_USER, l);
        app->settingsForm = hwnd;
        settings->skinDialogMessage = hostLibrary.dialogColors();
        skinWindow(hwnd, SKINNEDWND_TYPE_DIALOG);
        for (HWND control = GetWindow(hwnd, GW_CHILD); control; control = GetWindow(control, GW_HWNDNEXT)) {
            switch (GetDlgCtrlID(control)) {
            case IDC_SERVERS: {
                ListView_SetUnicodeFormat(control, TRUE);
                ListView_SetExtendedListViewStyleEx(control, LVS_EX_LABELTIP, LVS_EX_LABELTIP);
                skinWindow(control, SKINNEDWND_TYPE_LISTVIEW, SWLVS_FULLROWSELECT | SWLVS_SELALWAYS | SWLVS_DOUBLEBUFFER);
                attachListScrollbars(control);
                const int edgePx = MulDiv(16, windowDpi(control), 96);
                ListView_SetImageList(control, ImageList_Create(edgePx, edgePx, ILC_COLOR32, 4, 4), LVSIL_SMALL);
                LVCOLUMNW column{};
                ListView_InsertColumn(control, 0, &column);
                break;
            }
            case IDC_METERED_FORMAT: case IDC_UNMETERED_FORMAT:
                skinWindow(control, SKINNEDWND_TYPE_COMBOBOX);
                break;
            case IDC_METERED_RATE: case IDC_UNMETERED_RATE:
                SendMessageW(control, EM_SETLIMITTEXT, 5, 0);
                [[fallthrough]];
            case IDC_NAME: case IDC_URL: case IDC_USERNAME: case IDC_PASSWORD: case IDC_BUDGET:
                // Use the skin font while EDIT paints text, selection, password masks and the caret together.
                skinWindow(control, SKINNEDWND_TYPE_WINDOW);
                break;
            case IDC_UPGRADE_FAVORITES:
            case IDC_SHARED_ROOT: case IDC_FAVORITES: case IDC_ADD_SERVER: case IDC_REMOVE_SERVER:
            case IDC_IMPORT_BACKUP: case IDC_EXPORT_BACKUP:
            case IDOK: case IDCANCEL:
                skinWindow(control, SKINNEDWND_TYPE_BUTTON);
                break;
            default: skinWindow(control, SKINNEDWND_TYPE_STATIC); break;
            }
        }
        settings->select(hwnd, settings->selected);
        SetDlgItemInt(hwnd, IDC_BUDGET, settings->budget, FALSE);
        SendDlgItemMessageW(hwnd, IDC_NAME, EM_SETLIMITTEXT, 160, 0);
        SendDlgItemMessageW(hwnd, IDC_URL, EM_SETLIMITTEXT, 512, 0);
        SendDlgItemMessageW(hwnd, IDC_USERNAME, EM_SETLIMITTEXT, 160, 0);
        SendDlgItemMessageW(hwnd, IDC_PASSWORD, EM_SETLIMITTEXT, 512, 0);
        SendDlgItemMessageW(hwnd, IDC_BUDGET, EM_SETLIMITTEXT, 7, 0);
        return TRUE;
    }
    if (!settings) return FALSE;
    if (msg == WM_NCDESTROY && app->settingsForm == hwnd) app->settingsForm = nullptr;
    if (msg == app->serverSoftwareChanged) {
        for (const auto& profile : app->store.servers()) {
            auto saved = settings->savedAccounts.find(profile.id);
            if (saved != settings->savedAccounts.end() && saved->second.connectionRevision == profile.connectionRevision)
                saved->second.softwareType = profile.softwareType;
        }
        InvalidateRect(GetDlgItem(hwnd, IDC_SERVERS), nullptr, FALSE);
        return TRUE;
    }
    if (msg == WM_NOTIFY) {
        const auto* header = reinterpret_cast<const NMHDR*>(l);
        if (header->idFrom == IDC_SERVERS && header->code == LVN_GETDISPINFOW) {
            auto& row = reinterpret_cast<NMLVDISPINFOW*>(l)->item;
            if ((row.mask & LVIF_IMAGE) && row.iItem >= 0 && static_cast<size_t>(row.iItem) < settings->profiles.size())
                row.iImage = settings->serverImage(header->hwndFrom, row.iItem);
            return TRUE;
        }
    }
    if (settings->skinDialogMessage && (msg == WM_CTLCOLOREDIT ||
        (msg == WM_CTLCOLORSTATIC && !IsWindowEnabled(reinterpret_cast<HWND>(l)))))
        return settings->skinDialogMessage(hwnd, msg, w, l);
    if (settings->saving.valid()) {
        if (msg == WM_TIMER && w == 1 &&
            settings->saving.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
            KillTimer(hwnd, 1);
            try {
                settings->profiles = settings->saving.get();
                settings->selected = settings->savedSelection;
                EndDialog(GetParent(hwnd), IDOK);
            } catch (const std::exception& error) {
                EnableWindow(hwnd, TRUE);
                SetDlgItemTextW(hwnd, IDOK, L"Save");
                showError(GetParent(hwnd), error);
            }
        }
        return msg == WM_COMMAND || msg == WM_TIMER;
    }
    if (msg == WM_NOTIFY && !settings->loadingForm) {
        const auto* header = reinterpret_cast<const NMHDR*>(l);
        if (header->idFrom == IDC_SERVERS && header->code == LVN_ITEMCHANGED) {
            const auto& change = *reinterpret_cast<const NMLISTVIEW*>(l);
            if (change.iItem >= 0 && (change.uNewState & LVIS_SELECTED) && !(change.uOldState & LVIS_SELECTED)) {
                settings->read(hwnd);
                settings->select(hwnd, static_cast<size_t>(change.iItem));
            }
        }
        return FALSE;
    }
    if (msg != WM_COMMAND) return FALSE;
    if (LOWORD(w) == IDCANCEL) {
        EndDialog(GetParent(hwnd), IDCANCEL);
        return TRUE;
    }
    try {
        if ((HIWORD(w) == CBN_SELCHANGE && (LOWORD(w) == IDC_METERED_FORMAT || LOWORD(w) == IDC_UNMETERED_FORMAT)) ||
            (HIWORD(w) == BN_CLICKED && LOWORD(w) == IDC_FAVORITES)) {
            settings->enableQualityFields(hwnd);
            return TRUE;
        }
        if (LOWORD(w) == IDC_SHARED_ROOT && HIWORD(w) == BN_CLICKED) {
            settings->sharedRoot = IsDlgButtonChecked(hwnd, IDC_SHARED_ROOT) == BST_CHECKED;
            return TRUE;
        }
        if (!settings->loadingForm && HIWORD(w) == EN_CHANGE &&
            (LOWORD(w) == IDC_URL || LOWORD(w) == IDC_USERNAME || LOWORD(w) == IDC_PASSWORD)) {
            if (LOWORD(w) != IDC_PASSWORD && settings->selected < settings->profiles.size()) {
                auto& profile = settings->profiles[settings->selected];
                profile.url = getText(hwnd, IDC_URL);
                profile.user = getText(hwnd, IDC_USERNAME);
                settings->passwordHint(hwnd);
                const int row = static_cast<int>(settings->selected);
                ListView_RedrawItems(GetDlgItem(hwnd, IDC_SERVERS), row, row);
            }
            return TRUE;
        }
        if (LOWORD(w) == IDC_IMPORT_BACKUP) {
            if (auto backup = importConnections(GetParent(hwnd), plugin.hDllInstance, hostLibrary)) {
                settings->read(hwnd);
                settings->mergeBackup(std::move(*backup));
                settings->select(hwnd, settings->selected);
                SetDlgItemInt(hwnd, IDC_BUDGET, settings->budget, FALSE);
            }
            return TRUE;
        }
        if (LOWORD(w) == IDC_EXPORT_BACKUP) {
            settings->read(hwnd);
            exportConnections(GetParent(hwnd), plugin.hDllInstance, hostLibrary, [&](bool passwords) {
                settings->readCacheBudget(hwnd);
                return settings->backup(passwords);
            });
            return TRUE;
        }
        if (LOWORD(w) == IDC_ADD_SERVER) {
            settings->read(hwnd);
            auto empty = std::find_if(settings->profiles.begin(), settings->profiles.end(), Settings::emptyDraft);
            auto index = static_cast<size_t>(empty - settings->profiles.begin());
            if (empty == settings->profiles.end()) settings->profiles.emplace_back();
            settings->select(hwnd, index);
            SetFocus(GetDlgItem(hwnd, IDC_NAME));
            return TRUE;
        }
        if (LOWORD(w) == IDC_REMOVE_SERVER && !settings->profiles.empty()) {
            auto& profiles = settings->profiles;
            const auto index = settings->selected;
            if (profiles[index].id) settings->removed.push_back(profiles[index].id);
            profiles.erase(profiles.begin() + index);
            settings->select(hwnd, profiles.empty() ? 0 : std::min(index, profiles.size() - 1));
            SetFocus(GetDlgItem(hwnd, profiles.empty() ? IDC_ADD_SERVER : IDC_SERVERS));
            return TRUE;
        }
        if (LOWORD(w) != IDOK) return FALSE;
        settings->read(hwnd);
        std::vector<Server> updated;
        auto removed = settings->removed;
        size_t selection = 0;
        std::set<std::pair<std::string, std::string>> accounts;
        for (size_t i = 0; i < settings->profiles.size(); ++i) {
            auto s = settings->profiles[i];
            if (Settings::emptyDraft(s)) continue;
            try {
                s.url = normalizeUrl(s.url);
                if (s.id && !settings->sameAccount(s.id, s.url, s.user)) {
                    if (s.password.empty()) throw Error("Enter the password for the new server address or username.");
                    removed.push_back(s.id);
                    s.id = 0;
                }
                if (s.user.empty() || (!s.id && s.password.empty())) throw Error("Enter the server username and password.");
                if (!accounts.emplace(s.url, s.user).second) throw Error("This server and username already have a profile.");
            } catch (const std::exception&) {
                settings->select(hwnd, i);
                throw;
            }
            s.fillMissingName();
            if (i == settings->selected) selection = updated.size();
            updated.push_back(std::move(s));
        }
        settings->readCacheBudget(hwnd);
        if (!SetTimer(hwnd, 1, 30, nullptr)) throw Error("Could not start saving server settings.");
        settings->saving = std::async(std::launch::async,
            [store = &app->store, profiles = std::move(updated), removed = std::move(removed),
             budget = settings->budget, sharedRoot = settings->sharedRoot, library = settings->importedLibrary]() mutable {
                store->saveProfiles(profiles, budget, sharedRoot, removed, library ? &*library : nullptr);
                return profiles;
            });
        settings->savedSelection = selection;
        SetDlgItemTextW(hwnd, IDOK, L"Saving...");
        EnableWindow(hwnd, FALSE);
    } catch (const std::exception& error) {
        KillTimer(hwnd, 1);
        showError(GetParent(hwnd), error);
    }
    return TRUE;
}

void configure(HWND hwnd, Id preferred, bool add = false, ConnectionBackup* imported = nullptr) {
    app->refreshInputs();
    auto settings = Settings::load();
    if (imported) settings.mergeBackup(std::move(*imported));
    else if (add) {
        settings.selected = settings.profiles.size();
        settings.profiles.emplace_back();
    } else {
        for (size_t i = 0; i < settings.profiles.size(); ++i)
            if (settings.profiles[i].id == preferred) settings.selected = i;
    }
    if (showDialogForm(hwnd, IDD_SERVER, {plugin.hDllInstance, IDD_SERVER_FORM, settingsFormProc,
                                         reinterpret_cast<LPARAM>(&settings)}) == IDOK) {
        app->selectedServer = settings.profiles.empty() ? 0 : settings.profiles[settings.selected].id;
        app->wakeMaintenance(true);
        PostMessageW(plugin.hwndWinampParent, app->navigationChanged, 0, 0);
    }
}

bool serverContextMenu(UINT_PTR treeId, HWND owner, POINT position) {
    const auto node = app->navigation.find(treeId);
    if (node == app->navigation.end() || !node->second.branch || !node->second.server) return false;
    const Id server = node->second.server;
    HMENU menu = CreatePopupMenu();
    if (!menu) return false;
    AppendMenuW(menu, MF_STRING, IDC_SERVER_SETTINGS, L"Server &Settings...");
    const auto accounts = app->store.servers();
    const auto account = std::find_if(accounts.begin(), accounts.end(), [server](const Server& s) { return s.id == server; });
    if (account != accounts.end())
        AppendMenuW(menu, app->store.networkAvailable(server) ? MF_STRING : MF_GRAYED, IDC_SAVED_QUEUE, L"Saved Play &Queue...");
    if (account != accounts.end() && account->isNavidrome()) {
        AppendMenuW(menu, app->store.networkAvailable(server) ? MF_STRING : MF_GRAYED, IDC_SERVER_ADMIN, L"Server &Administration...");
        AppendMenuW(menu, app->store.networkAvailable(server) ? MF_STRING : MF_GRAYED, IDC_USER_ACCESS, L"&Users and Library Access...");
        AppendMenuW(menu, app->store.networkAvailable(server) ? MF_STRING : MF_GRAYED, IDC_SHARE_MANAGER, L"Share &Management...");
        AppendMenuW(menu, app->store.networkAvailable(server) ? MF_STRING : MF_GRAYED, IDC_JUKEBOX, L"&Jukebox...");
        AppendMenuW(menu, app->store.networkAvailable(server) ? MF_STRING : MF_GRAYED, IDC_MISSING_TRACKS, L"&Missing Tracks...");
    }
    MLSKINNEDPOPUP popup{};
    popup.cbSize = sizeof(popup);
    popup.hmenu = menu;
    popup.hwnd = owner;
    popup.fuFlags = TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON;
    popup.x = position.x;
    popup.y = position.y;
    popup.skinStyle = SMS_USESKINFONT;
    const UINT chosen = hostLibrary.popup(popup);
    DestroyMenu(menu);
    if (chosen == IDC_SERVER_SETTINGS && app) configure(owner, server);
    if (chosen == IDC_USER_ACCESS && app && account != accounts.end())
        app->userWindows[server].open(plugin.hwndWinampParent, owner, plugin.hDllInstance, hostLibrary, app->store, app->http, *account);
    if (chosen == IDC_SAVED_QUEUE && app && account != accounts.end())
        app->queueWindows[server].open(plugin.hwndWinampParent, owner, plugin.hDllInstance, hostLibrary, hostPlayer, app->store, app->http, app->playback, *account);
    if (chosen == IDC_MISSING_TRACKS && app && account != accounts.end())
        app->missingWindows[server].open(plugin.hwndWinampParent, owner, plugin.hDllInstance, hostLibrary, app->store, app->http, app->catalog, *account);
    if (chosen == IDC_SERVER_ADMIN && app && account != accounts.end())
        app->scanWindows[server].open(plugin.hwndWinampParent, owner, plugin.hDllInstance, hostLibrary, app->store, app->http, *account);
    if (chosen == IDC_SHARE_MANAGER && app && account != accounts.end())
        app->shareWindows[server].open(plugin.hwndWinampParent, owner, plugin.hDllInstance, hostLibrary, app->store, app->http, *account);
    if (chosen == IDC_JUKEBOX && app && account != accounts.end())
        app->jukebox.open(owner, plugin.hDllInstance, hostLibrary, app->store, app->http, *account);
    return true;
}

constexpr wchar_t listSkinProc[] = TS_PRODUCT_NAME_W L".ListSkinProc";

LRESULT CALLBACK libraryListProc(HWND list, UINT msg, WPARAM w, LPARAM l) {
    if (handleSkinnedListTouch(list, msg, w, l)) return 0;
    auto skinProc = reinterpret_cast<WNDPROC>(GetPropW(list, listSkinProc));
    if (msg == WM_LBUTTONDOWN) {
        LVHITTESTINFO hit{};
        hit.pt = {static_cast<short>(LOWORD(l)), static_cast<short>(HIWORD(l))};
        if (ListView_HitTest(list, &hit) < 0) {
            // The skin consumes empty-space clicks. Let SysListView32 track its own marquee.
            auto nativeProc = reinterpret_cast<WNDPROC>(GetClassLongPtrW(list, GCLP_WNDPROC));
            return CallWindowProcW(nativeProc, list, msg, w, l);
        }
    } else if (msg == WM_NCDESTROY) {
        if (reinterpret_cast<WNDPROC>(GetWindowLongPtrW(list, GWLP_WNDPROC)) == libraryListProc)
            SetWindowLongPtrW(list, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(skinProc));
        RemovePropW(list, listSkinProc);
    }
    return CallWindowProcW(skinProc, list, msg, w, l);
}

INT_PTR CALLBACK welcomeProc(HWND hwnd, UINT msg, WPARAM w, LPARAM l);

// Some Media Library skins paint a push button's text even when BS_ICON is set.
LRESULT CALLBACK columnButtonProc(HWND button, UINT message, WPARAM w, LPARAM l, UINT_PTR, DWORD_PTR) {
    const LRESULT result = DefSubclassProc(button, message, w, l);
    if (message != WM_PAINT && message != WM_PRINTCLIENT && message != WM_PRINT) return result;
    HDC dc = w ? reinterpret_cast<HDC>(w) : GetDC(button);
    if (!dc) return result;
    RECT rect{};
    GetClientRect(button, &rect);
    const int dpi = windowDpi(button);
    auto scaled = [dpi](int value) { return MulDiv(value, dpi, 96); };
    const int pressed = (SendMessageW(button, BM_GETSTATE, 0, 0) & BST_PUSHED) ? scaled(1) : 0;
    const int x = (rect.right - scaled(16)) / 2 + pressed;
    const int y = (rect.bottom - scaled(16)) / 2 + pressed;
    const COLORREF ink = IsWindowEnabled(button) ? hostLibrary.buttonTextColor() : GetSysColor(COLOR_GRAYTEXT);
    HBRUSH brush = CreateSolidBrush(ink);
    for (int start : {1, 6, 11}) {
        RECT outline{x + scaled(start), y + scaled(3), x + scaled(start + 4), y + scaled(13)};
        for (int i = 0; i < std::max(1, scaled(1)); ++i) {
            FrameRect(dc, &outline, brush);
            InflateRect(&outline, -1, -1);
        }
    }
    DeleteObject(brush);
    if (!w) ReleaseDC(button, dc);
    return result;
}

// The skin's static painter can interpret tag text as a mnemonic when Alt reveals keyboard cues.
LRESULT CALLBACK albumCaptionProc(HWND label, UINT message, WPARAM w, LPARAM l, UINT_PTR, DWORD_PTR data) {
    if (message != WM_PAINT && message != WM_PRINTCLIENT && message != WM_PRINT)
        return DefSubclassProc(label, message, w, l);
    PAINTSTRUCT paint{};
    HDC dc = w ? reinterpret_cast<HDC>(w) : BeginPaint(label, &paint);
    if (dc) {
        const int saved = SaveDC(dc);
        RECT area{};
        GetClientRect(label, &area);
        const HWND parent = GetParent(label);
        auto brush = reinterpret_cast<HBRUSH>(SendMessageW(parent, WM_CTLCOLORSTATIC,
            reinterpret_cast<WPARAM>(dc), reinterpret_cast<LPARAM>(label)));
        FillRect(dc, &area, brush ? brush : GetSysColorBrush(COLOR_BTNFACE));
        SelectObject(dc, reinterpret_cast<HFONT>(SendMessageW(reinterpret_cast<HWND>(data), WM_GETFONT, 0, 0)));
        SetBkMode(dc, TRANSPARENT);
        const auto title = dialogText(parent, GetDlgCtrlID(label));
        DrawTextW(dc, title.c_str(), -1, &area, DT_SINGLELINE | DT_VCENTER | DT_RIGHT | DT_NOPREFIX | DT_END_ELLIPSIS);
        RestoreDC(dc, saved);
    }
    if (!w) EndPaint(label, &paint);
    return 0;
}

LRESULT CALLBACK touchAlbumHeaderProc(HWND header, UINT message, WPARAM w, LPARAM l, UINT_PTR, DWORD_PTR minimum) {
    const auto result = DefSubclassProc(header, message, w, l);
    if (message == HDM_LAYOUT && result) {
        const auto layout = reinterpret_cast<HDLAYOUT*>(l);
        const int extra = std::max(0, static_cast<int>(minimum) - layout->pwpos->cy);
        layout->pwpos->cy += extra;
        layout->prc->top += extra;
    }
    return result;
}

LRESULT CALLBACK columnHeaderProc(HWND header, UINT message, WPARAM w, LPARAM l, UINT_PTR, DWORD_PTR parent) {
    if (message == WM_CONTEXTMENU)
        return SendMessageW(reinterpret_cast<HWND>(parent), message, reinterpret_cast<WPARAM>(header), l);
    const bool widthChanged = (message == HDM_SETITEMW || message == HDM_SETITEMA) && l &&
        (reinterpret_cast<const HDITEMW*>(l)->mask & HDI_WIDTH);
    if (widthChanged || message == WM_LBUTTONUP || (message == WM_MOUSEMOVE && (w & MK_LBUTTON)))
        PostMessageW(reinterpret_cast<HWND>(parent), albumHeaderChanged, reinterpret_cast<WPARAM>(header), 0);
    return DefSubclassProc(header, message, w, l);
}

class View {
public:
    View(HWND window, const Navigation& node)
        : hwnd(window), list(GetDlgItem(hwnd, IDC_TRACKS)), category(node.category), location(categoryLocation(category)) {
        skinWindow(hwnd, SKINNEDWND_TYPE_DIALOG);
        for (int id : {IDC_TRACKS, IDC_DETAIL_TILES}) {
            auto control = GetDlgItem(hwnd, id);
            ListView_SetExtendedListViewStyle(control, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER | LVS_EX_LABELTIP | LVS_EX_HEADERINALLVIEWS);
            ListView_SetUnicodeFormat(control, TRUE);
            if (!skinWindow(control, SKINNEDWND_TYPE_LISTVIEW, SWLVS_DOUBLEBUFFER | SWLVS_SELALWAYS))
                legacySkins.push_back(library(ML_IPC_SKIN_LISTVIEW, reinterpret_cast<WPARAM>(control)));
            // WACUP installs its window procedure above the common-controls subclass chain.
            auto proc = GetWindowLongPtrW(control, GWLP_WNDPROC);
            if (hostLibrary.nativeControls() && SetPropW(control, listSkinProc, reinterpret_cast<HANDLE>(proc)) &&
                !SetWindowLongPtrW(control, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(libraryListProc)))
                RemovePropW(control, listSkinProc);
            attachListScrollbars(control);
        }
        for (int id : {IDC_RESULTS, IDC_FILTER_FIRST, IDC_FILTER_SECOND, IDC_FILTER_THIRD}) {
            auto control = GetDlgItem(hwnd, id);
            ListView_SetUnicodeFormat(control, TRUE);
            ListView_SetExtendedListViewStyle(control, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER | LVS_EX_LABELTIP);
            skinWindow(control, SKINNEDWND_TYPE_LISTVIEW, SWLVS_FULLROWSELECT | SWLVS_SELALWAYS | SWLVS_DOUBLEBUFFER);
            attachListScrollbars(control);
        }
        for (int id : {IDC_TRACKS, IDC_RESULTS, IDC_FILTER_FIRST, IDC_FILTER_SECOND, IDC_FILTER_THIRD}) {
            SetWindowSubclass(ListView_GetHeader(GetDlgItem(hwnd, id)), columnHeaderProc, 1,
                              reinterpret_cast<DWORD_PTR>(hwnd));
        }
        for (int id : {IDC_DIVIDER_H, IDC_DIVIDER_V}) {
            auto divider = GetDlgItem(hwnd, id);
            hostLibrary.divider(divider, id == IDC_DIVIDER_V, dividerMoved, reinterpret_cast<LPARAM>(this));
        }
        skinWindow(GetDlgItem(hwnd, IDC_QUERY), SKINNEDWND_TYPE_EDIT, SWES_VCENTER);
        for (int id : {IDC_SEARCH_LABEL, IDC_STATUS})
            skinWindow(GetDlgItem(hwnd, id), SKINNEDWND_TYPE_STATIC);
        for (int id : {IDC_SORT_MENU, IDC_VIEW_OPTIONS, IDC_SOURCE_MENU, IDC_BACK, IDC_OPEN, IDC_PLAY, IDC_ENQUEUE, IDC_CACHE_MENU})
            skinWindow(GetDlgItem(hwnd, id), SKINNEDWND_TYPE_BUTTON);
        SetDlgItemTextW(hwnd, IDC_VIEW_OPTIONS, L"\u2261");
        tip = CreateWindowExW(WS_EX_TOPMOST, TOOLTIPS_CLASSW, nullptr, WS_POPUP | TTS_ALWAYSTIP | TTS_NOPREFIX,
            0, 0, 0, 0, hwnd, nullptr, plugin.hDllInstance, nullptr);
        if (tip) {
            TOOLINFOW tool{};
            tool.cbSize = sizeof(tool);
            tool.uFlags = TTF_IDISHWND | TTF_SUBCLASS;
            tool.hwnd = hwnd;
            tool.uId = reinterpret_cast<UINT_PTR>(GetDlgItem(hwnd, IDC_VIEW_OPTIONS));
            tool.lpszText = const_cast<wchar_t*>(L"View options (F2 to edit)");
            SendMessageW(tip, TTM_ADDTOOLW, 0, reinterpret_cast<LPARAM>(&tool));
        }
        IAccPropServices* accessibility = nullptr;
        CoCreateInstance(CLSID_AccPropServices, nullptr, CLSCTX_INPROC_SERVER, IID_IAccPropServices,
                         reinterpret_cast<void**>(&accessibility));
        for (int pane = 0; pane < 5; ++pane) {
            auto child = [&](const wchar_t* type, const wchar_t* text, DWORD style, int id) {
                return CreateWindowExW(0, type, text, WS_CHILD | style, 0, 0, 0, 0, hwnd,
                    reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), plugin.hDllInstance, nullptr);
            };
            auto button = child(L"Button", L"", WS_TABSTOP | BS_PUSHBUTTON, IDC_CHOOSE_COLUMNS + pane);
            auto label = child(L"Static", L"", SS_CENTERIMAGE | SS_ENDELLIPSIS | SS_NOPREFIX, IDC_COLUMN_CAPTION + pane);
            skinWindow(button, SKINNEDWND_TYPE_BUTTON);
            SetWindowSubclass(button, columnButtonProc, 1, 0);
            if (accessibility) accessibility->SetHwndPropStr(button, OBJID_CLIENT, CHILDID_SELF,
                                                            PROPID_ACC_NAME, L"Choose columns");
            skinWindow(label, SKINNEDWND_TYPE_STATIC);
            if (tip) {
                TOOLINFOW info{};
                info.cbSize = sizeof(info);
                info.hwnd = hwnd;
                info.uFlags = TTF_IDISHWND | TTF_SUBCLASS;
                info.uId = reinterpret_cast<UINT_PTR>(button);
                info.lpszText = const_cast<wchar_t*>(L"Choose columns");
                SendMessageW(tip, TTM_ADDTOOLW, 0, reinterpret_cast<LPARAM>(&info));
            }
        }
        if (accessibility) accessibility->Release();
        SendDlgItemMessageW(hwnd, IDC_QUERY, EM_SETLIMITTEXT, 256, 0);
    }
    ~View() {
        KillTimer(hwnd, viewTimer);
        KillTimer(hwnd, searchTimer);
        KillTimer(hwnd, coverSettleTimer);
        KillTimer(hwnd, coverRetryTimer);
        if (app) app->artwork.cancel(artGeneration);
        if (touchRowHeight) {
            for (int id : {IDC_TRACKS, IDC_RESULTS, IDC_FILTER_FIRST, IDC_FILTER_SECOND, IDC_FILTER_THIRD}) {
                HWND control = GetDlgItem(hwnd, id);
                if (ListView_GetImageList(control, LVSIL_SMALL) == touchRowHeight)
                    ListView_SetImageList(control, nullptr, LVSIL_SMALL);
            }
            ImageList_Destroy(touchRowHeight);
        }
        if (tip) DestroyWindow(tip);
        for (auto skin : legacySkins) if (skin) library(ML_IPC_UNSKIN_LISTVIEW, skin);
        if (images) {
            ListView_SetImageList(list, nullptr, LVSIL_SMALL);
            ListView_SetImageList(list, nullptr, LVSIL_NORMAL);
            ImageList_Destroy(images);
        }
    }
    void setCategory(BrowseKind kind) { category = kind; }
    void populateServers();
    void receive(SearchResult result);
    void receiveDetails(ViewDetails result);
    void filterSelectionChanged(int pane);
    void updatePreview();
    void saveOptions() { app->store.saveViewSettings(location.kind, writeViewOptions(location.kind, options)); }
    void displayOther(NMLVDISPINFOW& display);
    bool headerMenu(HWND target, POINT point);
    bool trackMenu(HWND control, POINT point);
    void showTrackMenu();
    void setStatus(std::string text) { message = std::move(text); updateStatus(); }
    void positionAlbumHeader(HWND changedHeader = nullptr);
    void filterEvent(int pane) {
        if (!fillingFilters && filtered()) PostMessageW(hwnd, filtersChanged, pane, 0);
    }
    void focusResults(bool preview) { previewFocus = preview; queueSelectionUpdate(); }
    void playPreview() { previewFocus = true; play(false); }
    void receiveArtwork();
    void scheduleArtwork() {
        if (!artworkUpdatePosted)
            artworkUpdatePosted = PostMessageW(hwnd, artworkViewportChanged, 0, 0) != FALSE;
    }
    void updateArtworkViewport(bool coversChanged = false);
    void settleCoverScroll() {
        if (fastCoverScroll && Clock::now() - lastCoverScroll < std::chrono::milliseconds(coverSettleMs)) return;
        KillTimer(hwnd, coverSettleTimer);
        if (std::exchange(fastCoverScroll, false)) updateArtworkViewport(true);
    }
    void fillTiles();
    void readList(std::optional<ViewOptions> layout = {});
    void searchChanged();
    void display(NMLVDISPINFOW& display);
    bool missingRow(bool preview, size_t row) const {
        if (preview) return row < static_cast<size_t>(previewCount()) && previewAt(row).metadata.missing;
        return showTracks() && !groupedAlbums() && row < static_cast<size_t>(rowCount()) && trackAt(row).metadata.missing;
    }
    void activate(int index);
    void command(int id, int notification);
    void sortColumn(int column, bool preview = false);
    void refresh();
    void refreshInputLayout();
    void updateButtons();
    void queueSelectionUpdate() {
        if (!selectionPending) selectionPending = PostMessageW(hwnd, selectionChanged, 0, 0) != FALSE;
    }
    void updateSelection();
    void layout(int width, int height);
    void finishDividerDrag();
    void beginDrag(const NMLISTVIEW& notification);
    void drag(POINT point, bool released);
    void cancelDrag();
    HWND hwnd, list;

private:
    struct Source {
        Id server;
        std::uint64_t revision = 0;
    };
    struct History {
        BrowseLocation location;
        std::string query;
        std::vector<LibraryItem> items;
        std::vector<Source> sources;
        int focused;
        std::string order;
        bool serverHasDiscNumbers;
    };
    struct ImageSlot {
        int row;
        std::uint64_t read;
        std::pair<Id, std::string> cover;
        std::int64_t nextCheckMs;
    };
    struct TileRange {
        int first = 0, end = 0;
        int count() const { return end - first; }
        bool contains(int row) const { return row >= first && row < end; }
    };

    BrowseKind category;
    BrowseLocation location;
    std::vector<BrowseLocation> draggedTargets;
    std::vector<Track> draggedTracks;
    std::string query;
    StationList stations;
    SortChoice order = defaultSort(BrowseKind::albums);
    unsigned shuffleSeed = std::random_device{}() | 1u;
    bool descending = false;
    std::string savedOrder() const { return std::string(descending ? "-" : "+") + order.key; }
    void applyOrder();
    void chooseOrder(SortChoice choice, bool reverse);
    std::vector<History> history;
    struct PlaylistSelection {
        HWND control;
        POINT point;
        Id server;
        std::int64_t revision;
        int row;
        std::vector<std::string> ids;
    };
    std::optional<PlaylistSelection> pendingPlaylistMenu;
    void enterCollection(BrowseLocation target, int row);
    std::vector<Server> servers;
    std::vector<LibraryItem> items;
    std::vector<Track> tracks;
    std::vector<Source> sources;
    bool loading = false;
    bool selectionPending = false;
    HIMAGELIST touchRowHeight = nullptr;
    int touchRowPixels = 0;
    void sizeReportRows();
#ifdef TANGERINE_DEBUG_TIMING
    double browseSeconds = 0;
#endif
    std::wstring selectionSummary;
    std::string message;
    std::vector<LRESULT> legacySkins;
    HWND tip = nullptr;
    Id currentServer = 0;
    int tileSize = 160;
    int preferredCoverSize = 0;
    std::string inputLayout;
    bool touch = false;
    bool narrowAlbums = false;
    std::array<ReportColumns, 5> reports;
    CustomTagFields customTags;
    bool serverHasDiscNumbers = false;
    std::string reportKey(int pane) const;
    ReportContext reportContext(int pane) const;
    std::vector<std::string>& configuredColumns(int pane);
    Columns reportFields(int pane) const;
    void chooseColumns(int pane, POINT point);
    std::string albumLayoutSnapshot() const {
        const auto saved = writeViewOptions(location.kind, options);
        SortTags snapshot;
        for (const auto key : {"mode", "albumArt", "albumResults", "albumLayout", "musicPreset", "albumsRight", "split_percentage"})
            snapshot.emplace(key, saved.at(key));
        return encodeSortTags(snapshot);
    }
    bool automaticPreviewFits = false;
    bool previewRight() const { return !options.automaticAlbumLayout && options.albumsRight; }
    bool touchAlbums() const { return touch && albumActions() && showTiles() && !showTracks(); }
    bool coverDetails() const { return narrowAlbums || options.coverDetails; }
    const std::vector<std::string>& displayColumns() const {
        static const std::vector<std::string> albumCredits{"name", "albumArtist"};
        if (narrowAlbums) return albumCredits;
        return showTracks() ? options.trackColumns : options.itemColumns;
    }
    bool useNarrowAlbums(int width) const {
        if (hasPreview() && previewRight()) width = MulDiv(width, options.splitPercent, 100);
        return touchAlbums() && width < MulDiv(540, windowDpi(hwnd), 96);
    }
    int coverPixels() const {
        if (narrowAlbums) return MulDiv(52, windowDpi(hwnd), 96);
        return preferredCoverSize ? preferredCoverSize : automaticCoverSize();
    }
    bool wantsTouch() const {
        return inputLayout == "touch" || (inputLayout == "automatic" && hasTouchOnlyInput());
    }
    int automaticCoverSize() const {
        return std::clamp(MulDiv(160, windowDpi(hwnd), 96), 96, 384);
    }
    ViewOptions options;
    std::shared_ptr<const BrowsePage> projectionSource;
    ViewProjection projection;
    FilterSelection filterSelection;
    std::shared_ptr<const AlbumResultTracks> previewTracks;
    std::vector<size_t> previewOrder;
    std::vector<int> previewSelection;
    std::map<Id, std::string> cacheLabels;
    bool detailsPending = false;
    bool previewFocus = false, fillingFilters = false, projecting = false;
    SplitPanePreview panePreview;
    RECT paneBounds{};
    RECT albumTableBounds{};
    int albumCaptionPane = -1;
    int paneGap = 0;
    void layoutPanes(int dividerPosition, bool dragging);
    static void CALLBACK dividerMoved(HWND divider, INT pos, LPARAM param);
    HIMAGELIST images = nullptr;
    bool detailRows = false;
    int tileColumnCount = 0;
    bool addingTiles = false;
    std::map<int, UINT> restoreTileState;
    ArtworkLoader::Generation artGeneration = 0;
    std::vector<ImageSlot> slots;
    std::map<int, int> slotForRow;
    struct MissingCover {
        std::pair<Id, std::string> cover;
        Clock::time_point retryAt;
        std::chrono::milliseconds delay{0};
    };
    std::map<int, MissingCover> missingArt;
    std::uint64_t artRead = 0;
    bool artworkUpdatePosted = false;
    TileRange visibleArt, nearbyArt;
    Clock::time_point lastCoverScroll{};
    int predictedCoverOffset = 0;
    bool fastCoverScroll = false;
    TileRange visibleTileRows() const;
    int imageBudget() const {
        return std::min(192, static_cast<int>(24 * MiB / (tileSize * tileSize * 4)));
    }

    BrowseKind sourceKind(const ViewOptions& settings) const {
        return location.kind == BrowseKind::albums && (settings.mode != ViewMode::covers || !settings.musicPreset.empty()) ?
            BrowseKind::tracks : location.kind;
    }
    BrowseKind sourceKind() const { return sourceKind(options); }
    bool radio() const { return location.kind == BrowseKind::radio; }
    void filterStations();
    bool groupedAlbums() const { return trackView(sourceKind()) && options.mode == ViewMode::covers; }
    bool filtered() const { return options.mode == ViewMode::filtered; }
    bool projectedList() const { return filtered() || (options.mode == ViewMode::list && trackView(sourceKind())); }
    bool showTracks() const { return trackView(sourceKind()) && !groupedAlbums(); }
    bool albumActions() const {
        return groupedAlbums() || location.kind == BrowseKind::albums || location.kind == BrowseKind::genreAlbums ||
               location.kind == BrowseKind::artistAlbums || location.kind == BrowseKind::favorites;
    }
    bool showTiles() const {
        return options.mode == ViewMode::covers ? options.albumArt : (filtered() && options.resultArt);
    }
    bool supportsPreview() const {
        return trackView(location.kind) || albumActions() || location.kind == BrowseKind::playlists;
    }
    bool hasPreview() const { return options.mode == ViewMode::covers && supportsPreview() &&
        (options.automaticAlbumLayout ? automaticPreviewFits : options.albumResults); }
    int rowCount() const {
        if (groupedAlbums()) return static_cast<int>(projection.albums.size());
        if (projectedList()) return static_cast<int>(projection.matches.size());
        return static_cast<int>(showTracks() ? tracks.size() : items.size());
    }
    const Track& trackAt(int row) const {
        return projectedList() ? projectionSource->tracks[projection.matches[row]] : tracks[row];
    }
    const LibraryItem& itemAt(int row) const {
        if (groupedAlbums()) return projection.albums[row].item;
        return filtered() ? projectionSource->items[projection.matches[row]] : items[row];
    }
    int previewCount() const { return previewTracks ? static_cast<int>(previewTracks->size()) : 0; }
    size_t previewIndex(int row) const { return previewOrder.empty() ? static_cast<size_t>(row) : previewOrder[row]; }
    const Track& previewAt(int row) const { return previewTracks->at(previewIndex(row)); }
    SortChoice previewSort() const {
        const bool playlist = location.kind == BrowseKind::playlists || location.kind == BrowseKind::playlistTracks;
        return savedSort(BrowseKind::albumTracks, options.previewSort,
                         defaultSort(playlist ? BrowseKind::playlistTracks : BrowseKind::albumTracks));
    }
    void reorderPreview(std::shared_ptr<const AlbumResultTracks> rows);
    const BrowseLocation* targetAt(int index) const {
        if (showTracks() || index < 0 || index >= rowCount()) return nullptr;
        const auto& target = itemAt(index).target;
        return &target;
    }
    void startSearch();
    void resetContent();
    void resetLocation();
    void changePresentation();
    void resizeColumns();
    void setColumns();
    void project(bool reorder = false);
    void configureView(int id);
    void setCoverSize(int size);
    void clearPreview();
    void previewCountChanged();
    void popup(int button);
    void updateRowCount();
    bool detailTiles() const { return GetDlgCtrlID(list) == IDC_DETAIL_TILES; }
    std::map<int, UINT> tileSelection() const {
        auto state = restoreTileState;
        for (int row = ListView_GetNextItem(list, -1, LVNI_SELECTED); row >= 0;
             row = ListView_GetNextItem(list, row, LVNI_SELECTED))
            state[row] |= LVIS_SELECTED;
        const int focus = ListView_GetNextItem(list, -1, LVNI_FOCUSED);
        if (focus >= 0) state[focus] |= LVIS_FOCUSED;
        return state;
    }
    void clearList() {
        restoreTileState.clear();
        if (detailTiles()) ListView_DeleteAllItems(list);
        else ListView_SetItemCount(list, 0);
    }
    void replaceRows(const std::function<void()>& replace, bool newContents = true);
    void resetImages();
    int imageFor(int row);
    void back();
    void play(bool enqueue);
    void cache(bool pin);
    const LibraryItem* selectedPlaylist(bool smartOnly = false) const;
    std::vector<Server> playlistAccounts(Id only = 0) const;
    void updateStatus();
    std::string trackValue(const Track& track, std::string_view field) const {
        if (isFilenameField(field)) return filenameCell(track, field);
        if (field == "cache") {
            auto it = cacheLabels.find(track.key);
            if (it != cacheLabels.end()) return it->second;
        }
        return browseField(track, field);
    }
    std::vector<Track> selection();
    std::vector<BrowseLocation> selectedTargets() const;
    std::optional<BrowseLocation> sharingTarget() const;
    const Server* selected() const;
};

const Server* View::selected() const {
    auto it = std::find_if(servers.begin(), servers.end(),
        [this](const Server& server) { return server.id == currentServer; });
    return it == servers.end() ? nullptr : &*it;
}

void View::populateServers() {
    inputLayout = app->store.inputLayout();
    touch = wantsTouch();
    preferredCoverSize = app->store.coverSize();
    tileSize = preferredCoverSize ? preferredCoverSize : automaticCoverSize();
    servers = app->store.servers();
    resetLocation();
}

void View::resetLocation() {
    reports = {};
    if (!history.empty()) SetDlgItemTextW(hwnd, IDC_QUERY, L"");
    history.clear();
    location = categoryLocation(category);
    location.library = app->sourceLibrary;
    startSearch();
}

void View::resetContent() {
    stations = {};
    KillTimer(hwnd, playlistMenuTimer);
    pendingPlaylistMenu.reset();
    cancelDrag();
    app->cancelSearch(hwnd);
    clearPreview();
    serverHasDiscNumbers = false;
    projecting = false;
    detailsPending = false;
    cacheLabels.clear();
    fillingFilters = true;
    for (int i = 0; i < 3; ++i) ListView_SetItemCount(GetDlgItem(hwnd, IDC_FILTER_FIRST + i), 0);
    fillingFilters = false;
    loading = false;
    sources.clear();
#ifdef TANGERINE_DEBUG_TIMING
    browseSeconds = 0;
#endif
    selectionSummary.clear();
    message.clear();
    clearList();
    projection = {};
    projectionSource.reset();
    filterSelection = {};
    items.clear();
    tracks.clear();
    resetImages();
    if (servers.empty()) return;
    const auto settings = app->store.viewSettings(location.kind);
    options = readViewOptions(location.kind, settings, app->store.textCatalog(), &customTags);
    auto saved = sourceKind() == location.kind ? app->store.browseOrder(location.kind) : options.trackSort;
    order = savedSort(sourceKind(), saved, defaultSort(location.kind, trackView(sourceKind())));
    order.shuffleSeed = shuffleSeed;
    descending = order.descending;
    for (const auto& server : servers) {
        if (!app->includesServer(server.id) || (location.server && location.server != server.id)) continue;
        sources.push_back({server.id});
        if (radio()) stations.load(app->radioRequests, app->store, app->http, server);
    }
    SetTimer(hwnd, viewTimer, stations.loading() ? 111 : viewRefreshMs, nullptr);
    currentServer = sources.empty() ? 0 : sources.front().server;
    changePresentation();
    updateButtons();
    updateStatus();
}

void View::searchChanged() {
    const auto text = getText(hwnd, IDC_QUERY);
    if (query == text) return;
    if (radio()) {
        query = text;
        filterStations();
        return;
    }
    const auto caret = app->navigation.find(hostLibrary.selection());
    if (!text.empty() && history.empty() && sources.size() == 1 &&
        caret != app->navigation.end() && caret->second.branch) {
        // Searching from the single-server landing view now selects its category.
        selectSources(category, app->sourceServers, currentServer, app->sourceLibrary);
        return;
    }
    startSearch();
}

void View::startSearch() {
    KillTimer(hwnd, searchTimer);
    query = getText(hwnd, IDC_QUERY);
    resetContent();
    if (radio()) return;
    auto request = location;
    request.kind = sourceKind();
    for (const auto& source : sources) app->catalog.request(source.server, request);
    readList();
}

void View::filterStations() {
    replaceRows([&] {
        items = stations.matching(query);
        sortRows(items, order, descending);
    });
}

void View::readList(std::optional<ViewOptions> layout) {
    if (sources.empty()) return;
    loading = true;
    auto request = location;
    const auto& settings = layout ? *layout : options;
    request.kind = sourceKind(settings);
    auto sort = order;
    sort.descending = descending;
    if (layout) {
        const auto saved = request.kind == location.kind ? app->store.browseOrder(location.kind) : settings.trackSort;
        sort = savedSort(request.kind, saved, defaultSort(location.kind, trackView(request.kind)));
        sort.shuffleSeed = shuffleSeed;
        for (const auto& source : sources) app->catalog.request(source.server, request);
    }
    const bool project = settings.mode == ViewMode::filtered || trackView(request.kind);
    auto reuse = layout && request.kind == sourceKind() ? projectionSource : nullptr;
    app->search(hwnd, [owner = app.get(), sources = sources, request, query = query,
        project, settings, viewKind = location.kind, reusedTags = reuse ? customTags : CustomTagFields{}, selection = layout ? FilterSelection{} : filterSelection, sort, reuse,
        layout = std::move(layout), labels = cacheLabels, reuseDiscNumbers = serverHasDiscNumbers](const Cancelled& cancelled) {
        SearchResult result;
        result.customTags = reuse ? reusedTags : savedCustomTagFields(viewKind, owner->store.viewSettings(viewKind));
        result.layout = layout;
        result.sort = sort;
        result.serverHasDiscNumbers = reuse && reuseDiscNumbers;
        result.rows = std::make_shared<BrowsePage>();
        for (const auto& source : sources) {
            if (cancelled()) return result;
            if (reuse) { result.revisions[source.server] = source.revision; continue; }
            result.revisions[source.server] = owner->catalog.state(source.server, request).revision;
            bool sourceHasDiscNumbers = false;
            auto rows = owner->store.browseList(source.server, request, query,
                result.serverHasDiscNumbers ? nullptr : &sourceHasDiscNumbers, &result.customTags);
            result.serverHasDiscNumbers |= sourceHasDiscNumbers;
            for (auto& item : rows.items) item.target.server = source.server;
            std::move(rows.items.begin(), rows.items.end(), std::back_inserter(result.rows->items));
            std::move(rows.tracks.begin(), rows.tracks.end(), std::back_inserter(result.rows->tracks));
        }
        if (project) {
            result.projectedRows = reuse ? reuse : result.rows;
            result.projection = projectRows(*result.projectedRows, trackView(request.kind), settings, selection,
                sort, sort.descending, {}, labels, cancelled);
        }
        else if (!cancelled()) {
            if (reuse) *result.rows = *reuse;
            if (trackView(request.kind)) sortRows(result.rows->tracks, sort, sort.descending);
            else sortRows(result.rows->items, sort, sort.descending);
        }
        return result;
    });
    updateStatus();
}

void View::updateRowCount() {
    if (detailTiles()) fillTiles();
    else ListView_SetItemCountEx(list, rowCount(), LVSICF_NOSCROLL | LVSICF_NOINVALIDATEALL);
    resizeColumns();
    scheduleArtwork();
    InvalidateRect(list, nullptr, FALSE);
    updateSelection();
}

void View::fillTiles() {
    if (!detailTiles() || addingTiles) return;
    const int goal = rowCount();
    int row = ListView_GetItemCount(list);
    if (row == goal) return;
    addingTiles = true;
    if (row > goal) { ListView_DeleteAllItems(list); row = 0; }
    // Only real list items can carry the subitem array that native tile view draws.
    // The list retains column numbers. Text, covers and metadata stay in our catalog.
    ListView_SetItemCount(list, goal);
    const auto& keys = displayColumns();
    std::vector<UINT> subitems;
    for (UINT col = 1; col < keys.size() && col <= 20; ++col) subitems.push_back(col);
    LVITEMW item{};
    item.mask = LVIF_TEXT | LVIF_IMAGE | LVIF_COLUMNS;
    item.pszText = LPSTR_TEXTCALLBACKW;
    item.iImage = I_IMAGECALLBACK;
    item.cColumns = static_cast<UINT>(subitems.size());
    item.puColumns = subitems.data();
    const auto deadline = Clock::now() + std::chrono::milliseconds(5);
    bool failed = false;
    SendMessageW(list, WM_SETREDRAW, FALSE, 0);
    for (; row < goal; ++row) {
        item.iItem = row;
        if (ListView_InsertItem(list, &item) < 0) { failed = true; break; }
        for (const auto col : subitems) ListView_SetItemText(list, row, col, LPSTR_TEXTCALLBACKW);
        auto saved = restoreTileState.find(row);
        if (saved != restoreTileState.end()) {
            ListView_SetItemState(list, row, saved->second, LVIS_FOCUSED | LVIS_SELECTED);
            if (saved->second & LVIS_FOCUSED) ListView_EnsureVisible(list, row, FALSE);
            restoreTileState.erase(saved);
        }
        if ((row % 16) == 15 && Clock::now() >= deadline) { ++row; break; }
    }
    SendMessageW(list, WM_SETREDRAW, TRUE, 0);
    addingTiles = false;
    InvalidateRect(list, nullptr, FALSE);
    scheduleArtwork();
    if (row < goal && !failed) PostMessageW(hwnd, populateTiles, 0, 0);
}

void View::receive(SearchResult search) {
    loading = false;
    if (!search.error.empty()) { message = std::move(search.error); updateStatus(); return; }
#ifdef TANGERINE_DEBUG_TIMING
    browseSeconds = search.seconds;
#endif
    serverHasDiscNumbers = search.serverHasDiscNumbers;
    for (auto& source : sources) source.revision = search.revisions.at(source.server);
    app->submitDetails(hwnd, {});
    projecting = detailsPending = false;
    replaceRows([&] {
        if (search.layout) {
            reports = {};
            options = std::move(*search.layout);
            order = search.sort;
            descending = order.descending;
            filterSelection = {};
        }
        if (customTags.tracks != search.customTags.tracks || customTags.albums != search.customTags.albums)
            for (auto& report : reports) report.fieldsChanged();
        customTags = std::move(search.customTags);
        projection = std::move(search.projection);
        projectionSource = std::move(search.projectedRows);
        items.clear();
        tracks.clear();
        if (!projectionSource) { items = std::move(search.rows->items); tracks = std::move(search.rows->tracks); }
    });
}

void View::chooseOrder(SortChoice choice, bool reverse) {
    const auto previous = savedOrder();
    if (std::string_view(choice.key) == "random") shuffleSeed = std::random_device{}() | 1u;
    order = choice;
    order.shuffleSeed = shuffleSeed;
    descending = reverse;
    if (previous == savedOrder() && std::string_view(order.key) != "random") return;
    if (sourceKind() == location.kind) app->store.saveBrowseOrder(location.kind, savedOrder());
    else { options.trackSort = savedOrder(); saveOptions(); }
    if (loading || std::string_view(order.key) == "sequence") readList();
    else if (projectionSource) { changePresentation(); project(true); }
    else applyOrder();
}

void View::sortColumn(int column, bool preview) {
    const auto& keys = !preview && showTiles() ? displayColumns() : reports[preview ? 1 : 0].visible;
    if (column < 0 || static_cast<size_t>(column) >= keys.size()) return;
    const std::string_view key = !preview && showTiles() && !coverDetails() ? std::string_view{"name"} : std::string_view{keys[column]};
    auto choices = sortChoices(preview ? BrowseKind::albumTracks : sourceKind());
    if (customTagField(key)) choices.push_back({std::string(key), wide(key.substr(4))});
    auto it = std::find_if(choices.begin(), choices.end(), [&](const SortChoice& choice) { return choice.key == key; });
    if (it == choices.end()) return;
    if (!preview) {
        chooseOrder(*it, key == order.key ? !descending : it->descending);
        return;
    }
    const auto previous = previewSort();
    const bool reverse = key == previous.key ? !previous.descending : it->descending;
    options.previewSort = std::string(reverse ? "-" : "+") + it->key;
    saveOptions();
    setColumns();
    if (previewTracks && !projecting) reorderPreview(previewTracks);
}

void View::applyOrder() {
    const int displayed = ListView_GetItemCount(list);
    const int focused = ListView_GetNextItem(list, -1, LVNI_FOCUSED);
    std::set<int> selectedRows;
    for (int row = ListView_GetNextItem(list, -1, LVNI_SELECTED); row >= 0;
         row = ListView_GetNextItem(list, row, LVNI_SELECTED)) selectedRows.insert(row);
    const auto indices = showTracks() ? sortRows(tracks, order, descending) : sortRows(items, order, descending);
    if (displayed && !indices.empty()) {
        ListView_SetItemState(list, -1, 0, LVIS_SELECTED | LVIS_FOCUSED);
        resetImages();
    }
    changePresentation();
    updateRowCount();
    if (displayed) {
        for (size_t row = 0; row < indices.size(); ++row) {
            const int old = static_cast<int>(indices[row]);
            const auto state = (old == focused ? LVIS_FOCUSED : 0) |
                               (selectedRows.count(old) ? LVIS_SELECTED : 0);
            if (state) ListView_SetItemState(list, static_cast<int>(row), state, state);
            if (old == focused) ListView_EnsureVisible(list, static_cast<int>(row), FALSE);
        }
        updateSelection();
    }
}

void View::refreshInputLayout() {
    const bool nextTouch = wantsTouch();
    if (touch != nextTouch) {
        touch = nextTouch;
        changePresentation();
        updateSelection();
    }
}

void View::refresh() {
    refreshInputLayout();
    if (radio()) {
        if (stations.availabilityChanged(app->store)) { startSearch(); return; }
        if (stations.poll()) {
            if (!stations.loading()) SetTimer(hwnd, viewTimer, viewRefreshMs, nullptr);
            filterStations();
        }
        return;
    }
    const auto now = Clock::now();
    if (images) updateArtworkViewport(std::any_of(missingArt.begin(), missingArt.end(), [&](const auto& entry) {
            return visibleArt.contains(entry.first) && now >= entry.second.retryAt;
        }));
    auto request = location;
    request.kind = sourceKind();
    if (!loading && !projecting) {
        for (const auto& source : sources) {
            if (app->catalog.state(source.server, request).revision != source.revision) { readList(); return; }
        }
    }
    if (!detailsPending && !loading) {
        std::map<Id, std::string> visible;
        auto collect = [&](HWND control, int total, bool preview) {
            auto first = std::max(0, ListView_GetTopIndex(control));
            auto end = std::min(total, first + ListView_GetCountPerPage(control) + 1);
            if (!preview && showTiles()) { auto range = visibleTileRows(); first = range.first; end = range.end; }
            for (int i = first; i < end; ++i) {
                auto& t = preview ? previewAt(i) : trackAt(i);
                visible.emplace(t.key, trackValue(t, "cache"));
            }
        };
        if (showTracks()) collect(list, rowCount(), false);
        if (hasPreview()) collect(GetDlgItem(hwnd, IDC_RESULTS), previewCount(), true);
        if (!visible.empty()) {
            detailsPending = true;
            app->submitDetails(hwnd, [store = &app->store, visible = std::move(visible)](const auto& cancelled) {
                ViewDetails result;
                auto& changes = result.cacheChanges.emplace();
                for (auto& [id, old] : visible) {
                    if (cancelled()) break;
                    auto value = browseField(store->track(id), "cache");
                    if (old != value) changes.emplace(id, std::move(value));
                }
                return result;
            });
        }
    }
    updateStatus();
}

void View::display(NMLVDISPINFOW& display) {
    auto& item = display.item;
    const auto row = item.iItem;
    if (row < 0 || row >= rowCount()) return;
    if (item.mask & LVIF_TEXT) {
        std::wstring text;
        const auto& columns = showTiles() ? displayColumns() : reports[0].visible;
        if (showTiles() && !coverDetails()) {
            text = showTracks() ? wide(browseField(trackAt(row), "name")) : wide(itemAt(row).target.title);
            if (touchAlbums()) {
                auto artist = browseField(itemAt(row), "albumArtist");
                if (!artist.empty()) text += L"\n" + wide(artist);
            }
        }
        else if (static_cast<size_t>(item.iSubItem) < columns.size()) {
            const auto& key = columns[item.iSubItem];
            text = formatCell(key, showTracks() ? trackValue(trackAt(row), key) : browseField(itemAt(row), key));
        }
        if (item.pszText && item.cchTextMax > 0) lstrcpynW(item.pszText, text.c_str(), item.cchTextMax);
    }
    if (item.mask & LVIF_IMAGE) item.iImage = showTiles() ? imageFor(row) : I_IMAGENONE;
}

void View::displayOther(NMLVDISPINFOW& info) {
    auto& item = info.item;
    if (!(item.mask & LVIF_TEXT) || !item.pszText || item.cchTextMax <= 0) return;
    std::wstring text;
    if (info.hdr.idFrom == IDC_RESULTS) {
        if (item.iItem >= 0 && item.iItem < previewCount() && static_cast<size_t>(item.iSubItem) < reports[1].visible.size()) {
            auto& key = reports[1].visible[item.iSubItem];
            text = formatCell(key, trackValue(previewAt(item.iItem), key));
        }
    } else {
        size_t pane = info.hdr.idFrom - IDC_FILTER_FIRST;
        if (pane < options.filters.size() && static_cast<size_t>(item.iItem) < projection.groups[pane].size()) {
            const auto& keys = reports[2+pane].visible;
            if (static_cast<size_t>(item.iSubItem) < keys.size()) {
                const auto& row = projection.groups[pane][item.iItem];
                text = summaryCell(row, keys[item.iSubItem]);
                if (keys[item.iSubItem] == "value" && text.empty()) text = L"(unknown)";
            }
        }
    }
    lstrcpynW(item.pszText, text.c_str(), item.cchTextMax);
}

void View::project(bool reorder) {
    if (!projectionSource) return;
    const bool refitReports = !reorder || projecting;
    projecting = detailsPending = true;
    app->submitDetails(hwnd, [source = projectionSource, songs = trackView(sourceKind()), settings = options,
        selection = filterSelection, sort = order, reverse = descending,
        indices = reorder ? nullptr : projection.order, refitReports, cache = cacheLabels](const auto& cancelled) {
        ViewDetails result;
        result.refitReports = refitReports;
        result.projection = projectRows(*source, songs, settings, selection, sort, reverse, indices, cache, cancelled);
        return result;
    });
    updateStatus();
}

void View::filterSelectionChanged(int pane) {
    if (fillingFilters || !filtered() || static_cast<size_t>(pane) >= options.filters.size()) return;
    auto control = GetDlgItem(hwnd, IDC_FILTER_FIRST + pane);
    std::set<std::wstring> selected;
    const auto& groups = projection.groups[pane];
    const bool all = ListView_GetNextItem(control, -1, LVNI_FOCUSED) == 0 && ListView_GetItemState(control, 0, LVIS_SELECTED);
    if (!all) {
        for (int i = ListView_GetNextItem(control, 0, LVNI_SELECTED); i > 0 && static_cast<size_t>(i) < groups.size();
             i = ListView_GetNextItem(control, i, LVNI_SELECTED)) selected.insert(groups[i].value);
    }
    if (selected == filterSelection[pane]) return;
    filterSelection[pane] = std::move(selected);
    for (size_t i = pane + 1; i < filterSelection.size(); ++i) filterSelection[i].clear();
    if (loading) readList();
    else project();
}

void View::receiveDetails(ViewDetails result) {
    projecting = detailsPending = false;
    if (!result.error.empty()) { message = std::move(result.error); updateStatus(); return; }
    if (result.cacheChanges) {
        if (result.cacheChanges->empty()) return;
        for (auto& [id, value] : *result.cacheChanges) cacheLabels[id] = std::move(value);
        InvalidateRect(list, nullptr, FALSE);
        if (hasPreview()) InvalidateRect(GetDlgItem(hwnd, IDC_RESULTS), nullptr, FALSE);
        if (filtered() && std::find(options.filters.begin(), options.filters.end(), "cache") != options.filters.end()) project();
        return;
    }
    if (result.preview) {
        if (!hasPreview()) return;
        if (result.previewSort != options.previewSort) {
            reorderPreview(std::move(result.preview));
            return;
        }
        auto control = GetDlgItem(hwnd, IDC_RESULTS);
        std::map<size_t, UINT> selection;
        if (result.preview == previewTracks) {
            const int focused = ListView_GetNextItem(control, -1, LVNI_FOCUSED);
            if (focused >= 0) selection[previewIndex(focused)] = LVIS_FOCUSED;
            for (int row = ListView_GetNextItem(control, -1, LVNI_SELECTED); row >= 0;
                 row = ListView_GetNextItem(control, row, LVNI_SELECTED))
                selection[previewIndex(row)] |= LVIS_SELECTED;
            if (!selection.empty()) ListView_SetItemState(control, -1, 0, LVIS_SELECTED | LVIS_FOCUSED);
        } else if (options.columnPolicies[reportKey(1)].automatic) reports[1].rowsChanged();
        const auto previousTagCount = customTags.tracks.size();
        customTags.tracks.merge(result.previewTagNames);
        if (previousTagCount != customTags.tracks.size()) reports[1].fieldsChanged();
        previewTracks = std::move(result.preview);
        previewOrder = std::move(result.previewOrder);
        previewCountChanged();
        for (int row = 0; !selection.empty() && row < previewCount(); ++row) {
            auto it = selection.find(previewIndex(row));
            if (it == selection.end()) continue;
            ListView_SetItemState(control, row, it->second, LVIS_SELECTED | LVIS_FOCUSED);
            if (it->second & LVIS_FOCUSED) ListView_EnsureVisible(control, row, FALSE);
            selection.erase(it);
        }
        updateSelection();
        return;
    }
    if (!projectionSource) return;
    replaceRows([&] { projection = std::move(result.projection); }, result.refitReports);
}

void View::replaceRows(const std::function<void()>& replace, bool newContents) {
    using Identity = std::tuple<Id, BrowseKind, std::string, std::string>;
    auto identity = [&](int row) -> Identity {
        if (showTracks()) {
            const auto& track = trackAt(row);
            return {track.server, BrowseKind::song, track.id, {}};
        }
        const auto& item = itemAt(row);
        return {item.target.server, item.target.kind, item.target.id,
                item.target.id.empty() ? item.target.title + '\x1f' + item.subtitle : std::string{}};
    };
    auto imageIdentity = [&](int row) {
        return std::make_pair(identity(row), showTracks() ? trackAt(row).coverId : itemAt(row).coverId);
    };
    std::map<std::pair<Identity, std::string>, std::deque<int>> painted;
    for (auto [row, slot] : slotForRow)
        if (row >= 0 && row < rowCount()) painted[imageIdentity(row)].push_back(slot);
    std::map<Identity, std::deque<UINT>> selected;
    const int focused = ListView_GetNextItem(list, -1, LVNI_FOCUSED);
    const int first = showTiles() ? visibleTileRows().first : ListView_GetTopIndex(list);
    std::optional<Identity> anchor;
    RECT oldBounds{};
    if (first >= 0 && first < rowCount() && ListView_GetItemRect(list, first, &oldBounds, LVIR_BOUNDS))
        anchor = identity(first);
    for (int row = ListView_GetNextItem(list, -1, LVNI_SELECTED); row >= 0 && row < rowCount();
         row = ListView_GetNextItem(list, row, LVNI_SELECTED))
        selected[identity(row)].push_back(LVIS_SELECTED | (row == focused ? LVIS_FOCUSED : 0));
    if (focused >= 0 && focused < rowCount() && !ListView_GetItemState(list, focused, LVIS_SELECTED))
        selected[identity(focused)].push_back(LVIS_FOCUSED);
    restoreTileState.clear();
    ListView_SetItemState(list, -1, 0, LVIS_SELECTED | LVIS_FOCUSED);
    clearPreview();
    fillingFilters = true;
    replace();
    if (newContents) {
        if (options.columnPolicies[reportKey(0)].automatic) reports[0].rowsChanged();
        for (size_t i = 0; filtered() && i < options.filters.size(); ++i)
            if (options.columnPolicies[reportKey(2 + i)].automatic) reports[2 + i].rowsChanged();
    }
    if (images && showTiles()) {
        artGeneration = app->artwork.reset(hwnd);
        visibleArt = nearbyArt = {};
        missingArt.clear();
        slotForRow.clear();
        for (auto& slot : slots) {
            slot.row = -1;
            slot.read = 0;
        }
        for (int row = 0; !painted.empty() && row < rowCount(); ++row) {
            auto found = painted.find(imageIdentity(row));
            if (found == painted.end()) continue;
            int slot = found->second.front();
            slots[slot - 1].row = row;
            slots[slot - 1].read = ++artRead;
            slotForRow[row] = slot;
            found->second.pop_front();
            if (found->second.empty()) painted.erase(found);
        }
    } else if (images) resetImages();
    if (filtered()) {
        for (size_t pane = 0; pane < options.filters.size(); ++pane) {
            auto control = GetDlgItem(hwnd, IDC_FILTER_FIRST + static_cast<int>(pane));
            const auto& groups = projection.groups[pane];
            const int first = ListView_GetTopIndex(control);
            ListView_SetItemCountEx(control, static_cast<int>(groups.size()), LVSICF_NOSCROLL);
            ListView_SetItemState(control, -1, 0, LVIS_SELECTED | LVIS_FOCUSED);
            const auto& selected = filterSelection[pane];
            if (selected.empty()) {
                ListView_SetItemState(control, 0, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
            } else {
                bool focus = true;
                for (size_t i = 1; i < groups.size(); ++i) if (selected.count(groups[i].value)) {
                    ListView_SetItemState(control, i, LVIS_SELECTED | (focus ? LVIS_FOCUSED : 0), LVIS_SELECTED | LVIS_FOCUSED);
                    focus = false;
                }
            }
            if (first > 0 && static_cast<size_t>(first) < groups.size()) ListView_EnsureVisible(control, first, FALSE);
            InvalidateRect(control, nullptr, FALSE);
        }
    }
    fillingFilters = false;
    changePresentation();
    updateRowCount();
    for (int i = 0; (!selected.empty() || anchor) && i < rowCount(); ++i) {
        auto key = identity(i);
        if (anchor && *anchor == key) {
            RECT bounds{};
            if (ListView_GetItemRect(list, i, &bounds, LVIR_BOUNDS))
                ListView_Scroll(list, 0, bounds.top - oldBounds.top);
            anchor.reset();
        }
        auto found = selected.find(key);
        if (found == selected.end()) continue;
        const UINT state = found->second.front();
        if (detailTiles() && i >= ListView_GetItemCount(list)) restoreTileState[i] = state;
        else ListView_SetItemState(list, i, state, LVIS_SELECTED | LVIS_FOCUSED);
        found->second.pop_front();
        if (found->second.empty()) selected.erase(found);
    }
    queueSelectionUpdate();
}

void View::clearPreview() {
    SetDlgItemTextW(hwnd, IDC_COLUMN_CAPTION + 1, L"Tracks");
    previewSelection.clear();
    ListView_SetItemCount(GetDlgItem(hwnd, IDC_RESULTS), 0);
    previewTracks.reset();
    previewOrder.clear();
    previewFocus = false;
}
void View::previewCountChanged() {
    auto control = GetDlgItem(hwnd, IDC_RESULTS);
    ListView_SetItemCountEx(control, previewCount(), LVSICF_NOSCROLL);
    InvalidateRect(control, nullptr, FALSE);
    resizeColumns();
}
void View::reorderPreview(std::shared_ptr<const AlbumResultTracks> rows) {
    detailsPending = true;
    app->submitDetails(hwnd, [rows = std::move(rows), setting = options.previewSort](const auto&) {
        return orderedPreview(rows, setting);
    });
}
void View::updatePreview() {
    if (!hasPreview() || projecting) return;
    std::vector<int> selected;
    for (int i = ListView_GetNextItem(list, -1, LVNI_SELECTED); i >= 0 && i < rowCount();
         i = ListView_GetNextItem(list, i, LVNI_SELECTED)) selected.push_back(i);
    if (selected == previewSelection) return;
    clearPreview();
    previewSelection = selected;
    SetDlgItemTextW(hwnd, IDC_COLUMN_CAPTION + 1, selected.size() == 1 ?
        wide(itemAt(selected.front()).target.title).c_str() : L"Tracks");
    positionAlbumHeader();
    if (groupedAlbums()) {
        auto preview = std::make_shared<AlbumResultTracks>();
        preview->source = projectionSource;
        auto& selectedRows = preview->selectedRows.emplace();
        for (int i : selected) {
            const auto& rows = projection.albums[i].rows;
            selectedRows.insert(selectedRows.end(), rows.begin(), rows.end());
        }
        reorderPreview(std::move(preview));
        return;
    }
    std::vector<BrowseLocation> targets;
    for (int i : selected) {
        const auto& target = itemAt(i).target;
        if (target.kind == BrowseKind::albumTracks || target.kind == BrowseKind::song || target.kind == BrowseKind::playlistTracks)
            targets.push_back(target);
    }
    detailsPending = true;
    app->submitDetails(hwnd, [targets = std::move(targets), setting = options.previewSort, owner = app.get()](const auto& cancelled) {
        auto page = std::make_shared<BrowsePage>();
        for (auto& target : targets) {
            if (cancelled()) return ViewDetails{};
            auto rows = resolveCollectionTracks(owner->store, owner->http, target, OfflineTracks::all);
            std::move(rows.begin(), rows.end(), std::back_inserter(page->tracks));
        }
        auto preview = std::make_shared<AlbumResultTracks>();
        preview->source = std::move(page);
        return orderedPreview(std::move(preview), setting);
    });
}

void View::resetImages() {
    artGeneration = app->artwork.reset(hwnd);
    visibleArt = nearbyArt = {};
    missingArt.clear();
    slots.clear();
    slotForRow.clear();
    artRead = 0;
    if (images) {
        ListView_SetImageList(list, nullptr, LVSIL_SMALL);
        ListView_SetImageList(list, nullptr, LVSIL_NORMAL);
        ImageList_Destroy(images);
        images = nullptr;
    }
}

int View::imageFor(int row) {
    if (!images) return I_IMAGENONE;
    scheduleArtwork();
    auto existing = slotForRow.find(row);
    if (existing != slotForRow.end()) {
        slots[existing->second - 1].read = ++artRead;
        return existing->second;
    }
    return 0;
}

View::TileRange View::visibleTileRows() const {
    if (!images || !showTiles() || !IsWindowVisible(list)) return {};
    const int count = std::min(rowCount(), ListView_GetItemCount(list));
    RECT client{};
    GetClientRect(list, &client);
    if (HWND header = ListView_GetHeader(list); header && IsWindowVisible(header)) {
        RECT bounds{};
        GetWindowRect(header, &bounds);
        MapWindowPoints(nullptr, list, reinterpret_cast<POINT*>(&bounds), 2);
        client.top = std::max(client.top, bounds.bottom);
    }
    if (!count || IsRectEmpty(&client)) return {};

    // GetTopIndex only supports report/list views. Auto-arranged icons have
    // the same bounds along the vertical axis within each grid row.
    auto firstMatching = [&](auto matches) {
        int low = 0, high = count;
        while (low < high) {
            const int mid = low + (high - low) / 2;
            RECT icon{};
            if (!ListView_GetItemRect(list, mid, &icon, LVIR_ICON)) return count;
            if (matches(icon)) high = mid;
            else low = mid + 1;
        }
        return low;
    };
    const int first = firstMatching([&](const RECT& icon) { return icon.bottom > client.top; });
    const int end = firstMatching([&](const RECT& icon) { return icon.top >= client.bottom; });
    return {first, std::max(first, end)};
}

void View::updateArtworkViewport(bool coversChanged) {
    const auto visible = visibleTileRows();
    artworkUpdatePosted = false;
    const int margin = std::min(visible.count(), std::max(1, (imageBudget() - visible.count()) / 2));
    if (!visible.count() || !visibleArt.count()) {
        predictedCoverOffset = 0;
        fastCoverScroll = false;
        lastCoverScroll = Clock::now();
    } else if (visible.first != visibleArt.first) {
        const auto time = Clock::now();
        const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(time - lastCoverScroll).count();
        lastCoverScroll = time;
        const int delta = visible.first - visibleArt.first;
        // A scrollbar jump establishes a new position. Project only recent, continuous motion.
        const bool continuous = elapsedMs <= 250 && std::abs(delta) <= 2 * visible.count();
        predictedCoverOffset = continuous ? static_cast<int>(std::clamp<std::int64_t>(
            std::int64_t(delta) * 150 / std::max<std::int64_t>(16, elapsedMs), -2 * margin, 2 * margin)) :
            (delta > 0 ? 1 : -1);
        fastCoverScroll = continuous && std::abs(predictedCoverOffset) >= std::max(2, visible.count() / 2);
        if (fastCoverScroll && !SetTimer(hwnd, coverSettleTimer, coverSettleMs, nullptr)) fastCoverScroll = false;
    }
    const int bias = std::clamp(predictedCoverOffset, -margin, margin);
    const TileRange nearby{visible.first - std::min(visible.first, margin - bias),
                           visible.end + std::min(margin + bias, rowCount() - visible.end)};
    if (!coversChanged && visible.first == visibleArt.first && visible.end == visibleArt.end &&
        nearby.first == nearbyArt.first && nearby.end == nearbyArt.end) return;
    visibleArt = visible;
    nearbyArt = nearby;
    for (auto it = missingArt.begin(); it != missingArt.end();) {
        if (!nearby.contains(it->first)) it = missingArt.erase(it);
        else ++it;
    }
    std::vector<int> rows;
    rows.reserve(nearby.count());
    const auto now = nowMs();
    const auto retryTime = Clock::now();
    auto nextRetry = Clock::time_point::max();
    auto add = [&](int row) {
        auto miss = missingArt.find(row);
        if (miss != missingArt.end()) {
            if (!visible.contains(row)) return;
            if (retryTime < miss->second.retryAt) {
                nextRetry = std::min(nextRetry, miss->second.retryAt);
                return;
            }
        }
        auto existing = slotForRow.find(row);
        if (existing == slotForRow.end() ||
            (visible.contains(row) && metadataCheckDue(slots[existing->second - 1].nextCheckMs, now))) rows.push_back(row);
    };
    for (int row = visible.first; row < visible.end; ++row) add(row);
    if (nextRetry != Clock::time_point::max()) {
        const auto delay = std::chrono::ceil<std::chrono::milliseconds>(nextRetry - retryTime);
        SetTimer(hwnd, coverRetryTimer, static_cast<UINT>(delay.count()), nullptr);
    } else KillTimer(hwnd, coverRetryTimer);
    const auto visibleCount = rows.size();
    const int shift = std::clamp(predictedCoverOffset, nearby.first - visible.first, nearby.end - visible.end);
    const TileRange predicted{visible.first + shift, visible.end + shift};
    for (int row = predicted.first; row < predicted.end; ++row)
        if (!visible.contains(row)) add(row);
    for (int i = 0; i < std::max(visible.first - nearby.first, nearby.end - visible.end); ++i) {
        if (i < visible.first - nearby.first && !predicted.contains(visible.first - 1 - i)) add(visible.first - 1 - i);
        if (i < nearby.end - visible.end && !predicted.contains(visible.end + i)) add(visible.end + i);
    }
    app->artwork.setViewport(artGeneration, tileSize, [this](int row) -> LibraryItem {
        if (showTracks()) {
            const auto& t = trackAt(row);
            return {{BrowseKind::song, t.id, t.title, t.server}, {}, t.coverId};
        }
        const auto& item = itemAt(row);
        return {item.target, {}, item.coverId};
    }, rows, visibleCount, fastCoverScroll);
}

void View::receiveArtwork() {
    const auto maxImages = static_cast<std::size_t>(std::max(imageBudget(), nearbyArt.count()));
    ArtworkLoader::CoverKeys changed;
    bool demandChanged = false;
    auto recordMiss = [&](const Thumbnail& thumbnail) {
        auto& miss = missingArt[thumbnail.row];
        miss.cover = thumbnail.cover;
        miss.delay = std::clamp(miss.delay * 2, std::chrono::milliseconds(500), std::chrono::milliseconds(120000));
        const bool visible = visibleArt.contains(thumbnail.row);
        miss.retryAt = visible ? Clock::now() + miss.delay : Clock::time_point{};
        if (visible) demandChanged = true;
    };
    for (const auto& thumbnail : app->artwork.take(artGeneration, &changed)) {
        if (!images || !nearbyArt.contains(thumbnail.row)) continue;
        if (thumbnail.cacheOnly && !fastCoverScroll && visibleArt.contains(thumbnail.row)) demandChanged = true;
        auto bitmap = thumbnailBitmap(tileSize, thumbnail.pixels);
        if (!bitmap) {
            if (!thumbnail.cacheOnly && !slotForRow.count(thumbnail.row)) recordMiss(thumbnail);
            continue;
        }
        int index = -1;
        ImageSlot slot{thumbnail.row, ++artRead, thumbnail.cover, thumbnail.cacheOnly ? 0 : thumbnail.nextCheckMs};
        auto existing = slotForRow.find(thumbnail.row);
        if (existing != slotForRow.end()) {
            if (ImageList_Replace(images, existing->second, bitmap, nullptr)) {
                index = existing->second;
                slots[index - 1] = std::move(slot);
            }
        } else if (slots.size() < maxImages) {
            index = ImageList_Add(images, bitmap, nullptr);
            if (index > 0) slots.push_back(std::move(slot));
        } else {
            auto oldest = std::min_element(slots.begin(), slots.end(),
                [this](const ImageSlot& a, const ImageSlot& b) {
                    return std::make_pair(nearbyArt.contains(a.row), a.read) <
                           std::make_pair(nearbyArt.contains(b.row), b.read);
                });
            int candidate = static_cast<int>(oldest - slots.begin()) + 1;
            if (ImageList_Replace(images, candidate, bitmap, nullptr)) {
                slotForRow.erase(oldest->row);
                *oldest = std::move(slot);
                index = candidate;
            }
        }
        DeleteObject(bitmap);
        if (index > 0) {
            slotForRow[thumbnail.row] = index;
            missingArt.erase(thumbnail.row);
            ListView_RedrawItems(list, thumbnail.row, thumbnail.row);
        } else if (existing == slotForRow.end()) {
            recordMiss(thumbnail);
        }
    }
    if (!changed.empty()) {
        for (auto& slot : slots) if (changed.count(slot.cover)) slot.nextCheckMs = 0;
        for (auto it = missingArt.begin(); it != missingArt.end();) {
            if (changed.count(it->second.cover)) it = missingArt.erase(it);
            else ++it;
        }
    }
    if (demandChanged || !changed.empty()) updateArtworkViewport(true);
}

void View::sizeReportRows() {
    // In report view the native row height follows the small image list.
    const int pixels = touch ? MulDiv(48, windowDpi(hwnd), 96) : 0;
    HIMAGELIST previous = touchRowHeight;
    if (!pixels && !previous) return;
    if (pixels != touchRowPixels) {
        touchRowHeight = pixels ? ImageList_Create(1, pixels, ILC_COLOR32, 0, 1) : nullptr;
        touchRowPixels = touchRowHeight ? pixels : 0;
    }
    for (int id : {IDC_TRACKS, IDC_RESULTS, IDC_FILTER_FIRST, IDC_FILTER_SECOND, IDC_FILTER_THIRD}) {
        auto control = GetDlgItem(hwnd, id);
        HIMAGELIST size = id == IDC_TRACKS && (control != list || showTiles()) ? nullptr : touchRowHeight;
        if (ListView_GetImageList(control, LVSIL_SMALL) != size)
            ListView_SetImageList(control, size, LVSIL_SMALL);
    }
    if (previous && previous != touchRowHeight) ImageList_Destroy(previous);
}

void View::changePresentation() {
    RECT client{};
    GetClientRect(hwnd, &client);
    narrowAlbums = useNarrowAlbums(client.right);
    for (int id : {IDC_TRACKS, IDC_DETAIL_TILES, IDC_RESULTS, IDC_FILTER_FIRST, IDC_FILTER_SECOND, IDC_FILTER_THIRD})
        setTouchListLayout(GetDlgItem(hwnd, id), touch, narrowAlbums && id == IDC_DETAIL_TILES);
    const int pixels = coverPixels();
    if (pixels != tileSize) {
        tileSize = pixels;
        resetImages();
    }
    const bool wantDetail = showTiles() && coverDetails();
    const bool switching = wantDetail != detailTiles();
    std::map<int, UINT> oldState;
    const bool wasFocused = GetFocus() == list;
    if (switching) {
        oldState = tileSelection();
        ListView_SetImageList(list, nullptr, LVSIL_NORMAL);
        ListView_SetImageList(list, nullptr, LVSIL_SMALL);
        clearList();
        ShowWindow(list, SW_HIDE);
        list = GetDlgItem(hwnd, wantDetail ? IDC_DETAIL_TILES : IDC_TRACKS);
        if (images) ListView_SetImageList(list, images, LVSIL_NORMAL);
        ShowWindow(list, SW_SHOWNA);
    }
    SetDlgItemTextW(hwnd, IDC_SORT_MENU, literalCaption(order.label).c_str());
    std::wstring caption = L"<All>";
    if (app->sourceServers.size() == 1 && selected()) {
        auto library = selected()->libraries.find(app->sourceLibrary);
        caption = wide(library == selected()->libraries.end() ? selected()->name : library->second);
    }
    else if (!app->sourceServers.empty()) caption = L"<Selected>";
    SetDlgItemTextW(hwnd, IDC_SOURCE_MENU, literalCaption(std::move(caption)).c_str());
    const bool tiles = showTiles();
    if (tiles && !images) {
        images = ImageList_Create(tileSize, tileSize, ILC_COLOR32, 1, 8);
        if (images) {
            auto color = ListView_GetBkColor(list);
            if (color == CLR_NONE) color = GetSysColor(COLOR_WINDOW);
            auto ink = ListView_GetTextColor(list);
            auto tone = [](unsigned base, unsigned text) { return (base * 7 + text) / 8; };
            const std::uint32_t fill = 0xff000000u | (tone(GetRValue(color), GetRValue(ink)) << 16) |
                (tone(GetGValue(color), GetGValue(ink)) << 8) | tone(GetBValue(color), GetBValue(ink));
            auto placeholder = thumbnailBitmap(tileSize,
                std::vector<std::uint32_t>(static_cast<std::size_t>(tileSize) * tileSize, fill));
            if (placeholder) {
                ImageList_Add(images, placeholder, nullptr);
                DeleteObject(placeholder);
            }
            if (ImageList_GetImageCount(images) != 1) {
                ImageList_Destroy(images);
                images = nullptr;
            }
        }
        if (images) {
            ImageList_SetBkColor(images, CLR_NONE);
            ListView_SetImageList(list, images, LVSIL_NORMAL);
        }
    }
    auto style = GetWindowLongPtrW(list, GWL_STYLE);
    const auto type = tiles ? LVS_ICON : LVS_REPORT;
    const auto newStyle = (style & ~(LVS_TYPEMASK | LVS_NOCOLUMNHEADER)) | type |
        (narrowAlbums ? LVS_NOCOLUMNHEADER : 0);
    if (style != newStyle) {
        SetWindowLongPtrW(list, GWL_STYLE, newStyle);
        SetWindowPos(list, nullptr, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
    }
    detailRows = false;
    if (tiles && coverDetails()) {
        // Hosts without tile view can still show the cover beside the metadata in report view.
        detailRows = ListView_SetView(list, LV_VIEW_TILE) != 1;
        if (detailRows) ListView_SetView(list, LV_VIEW_DETAILS);
    } else ListView_SetView(list, tiles ? LV_VIEW_ICON : LV_VIEW_DETAILS);
    ListView_SetImageList(list, detailRows ? images : nullptr, LVSIL_SMALL);
    ListView_SetExtendedListViewStyleEx(list, LVS_EX_FULLROWSELECT | LVS_EX_HIDELABELS,
        (!tiles || detailRows ? LVS_EX_FULLROWSELECT : 0) |
        (tiles && !coverDetails() && !touchAlbums() && !options.coverTitles ? LVS_EX_HIDELABELS : 0));
    const auto& keys = displayColumns();
    if (tiles && images) {
        const auto font = reinterpret_cast<HFONT>(SendMessageW(list, WM_GETFONT, 0, 0));
        HDC dc = GetDC(list);
        auto previous = SelectObject(dc, font);
        TEXTMETRICW metrics{};
        GetTextMetricsW(dc, &metrics);
        SelectObject(dc, previous);
        ReleaseDC(list, dc);
        const int gap = MulDiv(4, windowDpi(hwnd), 96);
        if (coverDetails() && !detailRows) {
            LVTILEVIEWINFO info{};
            info.cbSize = sizeof(info);
            info.dwMask = LVTVIM_TILESIZE | LVTVIM_COLUMNS;
            info.dwFlags = LVTVIF_FIXEDSIZE;
            info.sizeTile = {tileSize + MulDiv(160, windowDpi(hwnd), 96), tileSize + gap};
            info.cLines = std::min(20, static_cast<int>(keys.size()));
            ListView_SetTileViewInfo(list, &info);
        } else if (!detailRows) {
            ListView_SetIconSpacing(list, tileSize + gap, tileSize + (touchAlbums() ? 3 * metrics.tmHeight : options.coverTitles ? 2 * metrics.tmHeight : 0) + gap);
        }
    }
    SendDlgItemMessageW(hwnd, IDC_QUERY, EM_SETCUEBANNER, FALSE,
        reinterpret_cast<LPARAM>(showTracks() ? L"Search tracks" : L"Search this view"));
    setColumns();
    if (wantDetail) {
        if (tileColumnCount != static_cast<int>(keys.size())) {
            if (!switching) oldState = tileSelection();
            clearList();
            tileColumnCount = static_cast<int>(keys.size());
        }
        if (!oldState.empty()) restoreTileState = std::move(oldState);
        fillTiles();
    } else if (switching) {
        ListView_SetItemCountEx(list, rowCount(), LVSICF_NOSCROLL);
        for (auto [i, state] : oldState) if (i < rowCount()) {
            ListView_SetItemState(list, i, state, LVIS_SELECTED | LVIS_FOCUSED);
            if (state & LVIS_FOCUSED) ListView_EnsureVisible(list, i, FALSE);
        }
    }
    if (switching && wasFocused) SetFocus(list);
    RECT bounds{};
    GetClientRect(hwnd, &bounds);
    layout(bounds.right, bounds.bottom);
    InvalidateRect(list, nullptr, FALSE);
}

void View::activate(int index) {
    if (index < 0 || index >= rowCount()) return;
    if (showTracks() || radio()) {
        play(false);
        return;
    }
    if (groupedAlbums()) {
        if (!hasPreview()) { options.albumResults = true; saveOptions(); changePresentation(); }
        updatePreview();
        SetFocus(GetDlgItem(hwnd, IDC_RESULTS));
        return;
    }
    enterCollection(itemAt(index).target, index);
}

void View::enterCollection(BrowseLocation target, int row) {
    history.push_back({location, query, std::move(items), std::move(sources), row, savedOrder(), serverHasDiscNumbers});
    location = std::move(target);
    reports = {};
    SetDlgItemTextW(hwnd, IDC_QUERY, L"");
    startSearch();
    SetFocus(list);
}

void View::back() {
    if (history.empty()) {
        hostLibrary.goBack();
        return;
    }
    auto outer = std::move(history.back());
    history.pop_back();
    location = std::move(outer.location);
    reports = {};
    query = std::move(outer.query);
    SetDlgItemTextW(hwnd, IDC_QUERY, wide(query).c_str());
    KillTimer(hwnd, searchTimer);
    resetContent();
    if (projectedList() || groupedAlbums() || savedOrder() != outer.order) { startSearch(); return; }
    for (const auto& source : outer.sources) {
        app->catalog.request(source.server, location);
        if (source.revision != app->catalog.state(source.server, location).revision) { readList(); return; }
    }
    items = std::move(outer.items);
    sources = std::move(outer.sources);
    serverHasDiscNumbers = outer.serverHasDiscNumbers;
    updateRowCount();
    if (outer.focused >= 0 && outer.focused < rowCount()) {
        ListView_SetItemState(list, outer.focused, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
        ListView_EnsureVisible(list, outer.focused, FALSE);
    }
    SetFocus(list);
}

void View::updateSelection() {
    selectionPending = false;
#ifdef TANGERINE_DEBUG_TIMING
    const auto started = Clock::now();
#endif
    if (hasPreview()) updatePreview();
    const bool preview = hasPreview() && previewFocus;
    HWND active = preview ? GetDlgItem(hwnd, IDC_RESULTS) : list;
    const int total = preview ? previewCount() : rowCount();
    const bool songsView = preview || showTracks();
    const int selectedRows = ListView_GetSelectedCount(active);
    const int count = selectedRows ? selectedRows : total;
    std::int64_t seconds = 0, songs = 0;
    bool knownDuration = true, knownCount = true;
    auto include = [&](int i) {
        const auto duration = preview ? previewAt(i).duration : showTracks() ? trackAt(i).duration : itemAt(i).duration;
        const int n = songsView ? 1 : itemAt(i).songCount;
        knownDuration &= duration > 0 || n == 0;
        knownCount &= n >= 0;
        seconds += duration;
        songs += std::max(0, n);
    };
    if (selectedRows) {
        for (int i = ListView_GetNextItem(active, -1, LVNI_SELECTED); i >= 0 && i < total;
             i = ListView_GetNextItem(active, i, LVNI_SELECTED)) include(i);
    } else {
        for (int i = 0; i < count; ++i) include(i);
    }
    auto numberOf = [](std::int64_t n, const wchar_t* one, const wchar_t* many) {
        return std::to_wstring(n) + L" " + (n == 1 ? one : many);
    };
    selectionSummary = radio() ? numberOf(count, L"station", L"stations") :
        songsView ? numberOf(count, L"track", L"tracks") : numberOf(count, L"item", L"items");
    if (selectedRows) selectionSummary += L" selected";
    if (!songsView && count && knownCount) selectionSummary += L"  |  " + numberOf(songs, L"track", L"tracks");
    if (knownDuration && seconds > 0) {
        auto padded = [](std::int64_t n) { return (n < 10 ? L"0" : L"") + std::to_wstring(n); };
        selectionSummary += L" [" + (seconds >= 3600 ? std::to_wstring(seconds / 3600) + L":" +
            padded(seconds / 60 % 60) : std::to_wstring(seconds / 60)) + L":" + padded(seconds % 60) + L"]";
    }
    if (touch && selectedRows == 1) {
        const int row = ListView_GetNextItem(active, -1, LVNI_SELECTED);
        if (row >= 0 && row < total) {
            const auto& title = preview ? previewAt(row).title : showTracks() ? trackAt(row).title : itemAt(row).target.title;
            selectionSummary = wide(title) + L" selected";
        }
    }
#ifdef TANGERINE_DEBUG_TIMING
    const auto elapsed = selectedRows ? std::chrono::duration<double>(Clock::now() - started).count() : browseSeconds;
    if (!touch && count && elapsed > 0) {
        wchar_t timing[64]{};
        std::swprintf(timing, std::size(timing), L" in %.4f sec.", elapsed);
        selectionSummary += timing;
    }
#endif
    updateStatus();
    updateButtons();
}

void View::updateStatus() {
    auto server = selected();
    if (!server) return;
    if (radio()) {
        auto status = stations.status(app->store.offlineMode(), !query.empty(), rowCount() ? selectionSummary : L"");
        SetDlgItemTextW(hwnd, IDC_STATUS, status.c_str());
        return;
    }
    std::wstring status;
    auto request = location;
    request.kind = sourceKind();
    const bool waiting = std::any_of(sources.begin(), sources.end(), [&](const Source& source) {
        return app->catalog.state(source.server, request).pending;
    });
    if ((loading || projecting || waiting) && !rowCount()) status = L"Loading...";
    else if (!message.empty()) status = wide(message);
    else if (!app->playbackTrackingError.empty()) status = wide(app->playbackTrackingError);
    else {
        if (rowCount() == 0) status = showTracks() ? L"No tracks" : L"No results";
        else status = selectionSummary;
        const bool offline = app->store.offlineMode();
        std::int64_t pendingListens = 0;
        for (const auto& source : sources) {
            pendingListens += app->store.pendingListenCount(source.server);
            auto error = app->catalog.state(source.server, request).error;
            if (error.empty()) error = app->maintenanceError(source.server);
            if (error.empty() && !offline && !app->store.networkAvailable(source.server) && location.kind != BrowseKind::offline &&
                !localLocation(location)) error = "Server offline";
            if (!error.empty()) {
                const auto profile = std::find_if(servers.begin(), servers.end(),
                    [&](const Server& s) { return s.id == source.server; });
                status += L"  |  ";
                if (sources.size() > 1 && profile != servers.end()) status += wide(profile->name) + L": ";
                status += wide(error);
            }
        }
        if (pendingListens) status += L"  |  " + std::to_wstring(pendingListens) +
            (pendingListens == 1 ? L" listen pending" : L" listens pending");
    }
    if (server && app->store.offlineMode()) status = L"Offline  |  " + status;
    if (!history.empty()) status += L"  |  " + wide(location.title);
    if (!options.musicPreset.empty()) {
        for (auto& preset : musicPresets(location.kind))
            if (options.musicPreset == preset.key) { status += std::wstring(L"  |  ") + preset.label; break; }
    }
    if (server && servers.size() > 1 && sources.size() == 1) status += L"  |  " + wide(server->name);
    SetDlgItemTextW(hwnd, IDC_STATUS, status.c_str());
}

void View::updateButtons() {
    const bool haveServer = selected() != nullptr;
    const bool preview = hasPreview() && previewFocus;
    const bool haveRows = ListView_GetSelectedCount(preview ? GetDlgItem(hwnd, IDC_RESULTS) : list) > 0;
    EnableWindow(GetDlgItem(hwnd, IDC_QUERY), haveServer);
    EnableWindow(GetDlgItem(hwnd, IDC_OPEN), haveRows && !preview);
    for (int id : {IDC_PLAY, IDC_ENQUEUE, IDC_CACHE_MENU}) EnableWindow(GetDlgItem(hwnd, id), haveRows);
}

std::vector<Track> View::selection() {
    std::vector<Track> selectedTracks;
    const bool preview = hasPreview() && previewFocus;
    HWND active = preview ? GetDlgItem(hwnd, IDC_RESULTS) : list;
    for (int i = ListView_GetNextItem(active, -1, LVNI_SELECTED); i >= 0 && i < (preview ? previewCount() : rowCount());
         i = ListView_GetNextItem(active, i, LVNI_SELECTED)) {
        if (preview) selectedTracks.push_back(previewAt(i));
        else if (groupedAlbums()) {
            for (int row : projection.albums[i].rows) selectedTracks.push_back(projectionSource->tracks[row]);
        } else if (showTracks()) selectedTracks.push_back(trackAt(i));
    }
    return selectedTracks;
}

void View::beginDrag(const NMLISTVIEW& notification) {
    if (radio()) return;
    const bool preview = notification.hdr.idFrom == IDC_RESULTS;
    const int row = notification.iItem;
    if (row < 0) return;
    const auto control = notification.hdr.hwndFrom;
    const int pane = GetDlgCtrlID(control) - IDC_FILTER_FIRST;
    const bool filter = pane >= 0 && pane < 3;
    if (filter) {
        if (!filtered() || !projectionSource || row == 0 || static_cast<size_t>(row) >= projection.groups[pane].size() ||
            projection.groups[pane][row].albumRows.empty()) return;
        const bool selected = ListView_GetItemState(control, row, LVIS_SELECTED) != 0;
        std::set<std::pair<Id, std::string>> albums;
        for (int i = selected ? ListView_GetNextItem(control, 0, LVNI_SELECTED) : row;
             i >= 0; i = selected ? ListView_GetNextItem(control, i, LVNI_SELECTED) : -1) {
            for (int index : projection.groups[pane][i].albumRows) {
                auto target = trackView(sourceKind()) ? trackAlbum(projectionSource->tracks[index]) :
                    projectionSource->items[index].target;
                if (albums.emplace(target.server, target.id).second) draggedTargets.push_back(std::move(target));
            }
        }
    } else if (row >= (preview ? previewCount() : rowCount())) return;
    else if (preview || showTracks()) {
        previewFocus = preview;
        if (ListView_GetItemState(notification.hdr.hwndFrom, row, LVIS_SELECTED)) draggedTracks = selection();
        else if (preview) draggedTracks.push_back(previewAt(row));
        else draggedTracks.push_back(trackAt(row));
    } else if (const auto* target = targetAt(row)) {
        draggedTargets = ListView_GetItemState(list, row, LVIS_SELECTED) ?
            selectedTargets() : std::vector<BrowseLocation>{*target};
    }
    if (draggedTargets.empty() && draggedTracks.empty()) return;
    SetCapture(hwnd);
    POINT point = notification.ptAction;
    MapWindowPoints(notification.hdr.hwndFrom, hwnd, &point, 1);
    drag(point, false);
}

void View::cancelDrag() {
    draggedTargets.clear();
    draggedTracks.clear();
    if (GetCapture() == hwnd) ReleaseCapture();
}

void View::drag(POINT point, bool released) {
    if (draggedTargets.empty() && draggedTracks.empty()) return;
    mlDropItemStruct drop{};
    drop.type = hostLibrary.recordType();
    drop.p = point;
    if (!ClientToScreen(hwnd, &drop.p)) { cancelDrag(); return; }
    if (app->playlistEditor.drop(drop.p, released, draggedTargets, draggedTracks)) {
        if (released) cancelDrag();
        return;
    }
    drop.flags = released ? ML_HANDLEDRAG_FLAG_NOCURSOR : 0;
    library(ML_IPC_HANDLEDRAG, reinterpret_cast<WPARAM>(&drop));
    if (released) {
        auto targets = std::move(draggedTargets);
        auto tracks = std::move(draggedTracks);
        cancelDrag();
        if (drop.result > 0) {
            if (!tracks.empty()) app->sendTrackRecords(tracks, SelectionAction::drop, drop);
            else if (!targets.empty()) app->submitSelection(std::move(targets), SelectionAction::drop, drop);
        }
    }
}

std::vector<BrowseLocation> View::selectedTargets() const {
    std::vector<BrowseLocation> targets;
    for (int i = ListView_GetNextItem(list, -1, LVNI_SELECTED); i >= 0;
         i = ListView_GetNextItem(list, i, LVNI_SELECTED)) {
        auto* target = targetAt(i);
        if (!target) return {};
        targets.push_back(*target);
    }
    return targets;
}

void View::play(bool enqueue) {
    if (radio()) {
        auto selected = selectedTargets();
        if (selected.empty() || app->store.offlineMode()) return;
        if (!enqueue) hostPlayer.clearPlaylist();
        for (const auto& station : selected)
            hostPlayer.enqueue(wide(station.id).c_str(), wide(station.title).c_str(), -1);
        if (!enqueue) hostPlayer.startPlayback();
        return;
    }
    if (!showTracks() && !groupedAlbums() && !(hasPreview() && previewFocus)) {
        auto targets = selectedTargets();
        if (!targets.empty()) app->submitSelection(std::move(targets),
                                             enqueue ? SelectionAction::enqueue : SelectionAction::play);
        return;
    }
    auto items = selection();
    if (items.empty()) return;
    items.erase(std::remove_if(items.begin(), items.end(), [](const Track& track) {
        return (track.metadata.missing || !app->store.networkAvailable(track.server)) && app->store.track(track.key).bytes <= 0;
    }), items.end());
    if (items.empty()) {
        message = "No selected tracks are available for playback.";
        updateStatus();
        return;
    }
    message.clear();
    updateStatus();
    if (!enqueue) hostPlayer.clearPlaylist();
    for (const auto& track : items) {
        auto url = app->playlistFile(track);
        auto title = wide(playlistTitle(track));
        hostPlayer.enqueue(url.c_str(), title.c_str(), track.duration ? track.duration : -1);
    }
    if (!enqueue) hostPlayer.startPlayback();
}

void View::cache(bool pin) {
    if (radio()) return;
    if (!showTracks() && !groupedAlbums() && !(hasPreview() && previewFocus)) {
        auto targets = selectedTargets();
        if (!targets.empty()) app->submitSelection(std::move(targets), pin ? SelectionAction::pin : SelectionAction::unpin);
        return;
    }
    auto items = selection();
    if (items.empty()) return;
    app->store.pin(items, pin);
    app->wakeMaintenance();
    refresh();
}

const LibraryItem* View::selectedPlaylist(bool smartOnly) const {
    if (location.kind != BrowseKind::playlists || showTracks() || ListView_GetSelectedCount(list) != 1) return nullptr;
    const int row = ListView_GetNextItem(list, -1, LVNI_SELECTED);
    if (row < 0 || row >= rowCount()) return nullptr;
    const auto& item = itemAt(row);
    if (!smartOnly) return &item;
    const auto type = item.metadata.tags.find("smartPlaylist");
    return type != item.metadata.tags.end() && type->second == "1" ? &item : nullptr;
}

std::vector<Server> View::playlistAccounts(Id only) const {
    std::vector<Server> result;
    for (const auto& server : app->store.servers()) {
        if (server.isNavidrome() && app->includesServer(server.id) && (!only || server.id == only))
            result.push_back(server);
    }
    return result;
}

bool View::trackMenu(HWND control, POINT point) {
    const bool preview = control == GetDlgItem(hwnd, IDC_RESULTS) && hasPreview();
    if (!preview && (control != list || !showTracks())) return false;
    const int count = preview ? previewCount() : rowCount();
    int row;
    if (point.x == -1 && point.y == -1) {
        row = ListView_GetNextItem(control, -1, LVNI_FOCUSED);
        if (row < 0) row = ListView_GetNextItem(control, -1, LVNI_SELECTED);
        RECT label{};
        if (row < 0 || row >= count || !ListView_GetItemRect(control, row, &label, LVIR_LABEL)) return false;
        point = {label.left, label.bottom};
        ClientToScreen(control, &point);
    } else {
        LVHITTESTINFO hit{};
        hit.pt = point;
        ScreenToClient(control, &hit.pt);
        row = ListView_SubItemHitTest(control, &hit);
        if (row < 0 || row >= count) return false;
    }
    const auto& clicked = preview ? previewAt(row) : trackAt(row);
    const auto profile = std::find_if(servers.begin(), servers.end(), [&](const Server& s) { return s.id == clicked.server; });
    if (profile == servers.end() || !profile->isNavidrome()) return false;
    if (!ListView_GetItemState(control, row, LVIS_SELECTED)) {
        ListView_SetItemState(control, -1, 0, LVIS_SELECTED | LVIS_FOCUSED);
        ListView_SetItemState(control, row, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
    }
    SetFocus(control);
    previewFocus = preview;
    if (!app->store.networkAvailable(profile->id)) { setStatus("Server playlists are unavailable offline."); return true; }
    PlaylistSelection choice{control, point, profile->id, profile->connectionRevision, row, {}};
    for (int i = ListView_GetNextItem(control, -1, LVNI_SELECTED); i >= 0 && i < count; i = ListView_GetNextItem(control, i, LVNI_SELECTED)) {
        const auto& track = preview ? previewAt(i) : trackAt(i);
        if (track.server != profile->id) { setStatus("Select tracks from one server to use server playlists."); return true; }
        choice.ids.push_back(track.id);
    }
    if (choice.ids.empty()) return true;
    if (app->playlistChoices.valid() && app->playlistChoices.wait_for(std::chrono::seconds(0)) != std::future_status::ready) {
        setStatus("Loading server playlists...");
        return true;
    }
    app->playlistChoices = std::async(std::launch::async, [service = app.get(), server = *profile,
        song = choice.ids.size() == 1 ? choice.ids.front() : std::string{}] {
        auto account = service->store.server(server.id);
        if (account.connectionRevision != server.connectionRevision) throw Error("The server connection changed.");
        auto api = service->http.connect(account);
        PlaylistChoices choices;
        try { choices.destinations = api->editablePlaylists(); }
        catch (const std::exception& error) { choices.destinationError = wide(error.what()); }
        if (!song.empty()) {
            try { choices.containing = api->playlistsContaining(song); }
            catch (const std::exception& error) { choices.lookupError = wide(error.what()); }
        }
        return choices;
    });
    pendingPlaylistMenu = std::move(choice);
    setStatus("Loading server playlists...");
    SetTimer(hwnd, playlistMenuTimer, 111, nullptr);
    return true;
}

void View::showTrackMenu() {
    if (!pendingPlaylistMenu || !app->playlistChoices.valid() ||
        app->playlistChoices.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
    KillTimer(hwnd, playlistMenuTimer);
    auto context = std::move(*pendingPlaylistMenu);
    pendingPlaylistMenu.reset();
    setStatus({});
    auto choices = app->playlistChoices.get();
    auto sameSelection = [&] {
        if (GetFocus() != context.control || !IsWindowVisible(context.control)) return false;
        const bool preview = context.control != list;
        if (preview ? !hasPreview() : !showTracks()) return false;
        size_t index = 0;
        for (int row = ListView_GetNextItem(context.control, -1, LVNI_SELECTED); row >= 0;
             row = ListView_GetNextItem(context.control, row, LVNI_SELECTED)) {
            if (index >= context.ids.size() || row >= (preview ? previewCount() : rowCount())) return false;
            const auto& track = preview ? previewAt(row) : trackAt(row);
            if (track.server != context.server || track.id != context.ids[index++]) return false;
        }
        return index == context.ids.size();
    };
    if (!sameSelection()) return;
    HMENU menu = CreatePopupMenu();
    if (!menu) return;
    UINT next = 1;
    auto submenu = [&](const wchar_t* title, std::vector<ServerPlaylist>& playlists, const std::wstring& empty) {
        auto child = CreatePopupMenu();
        if (!child) return;
        std::stable_sort(playlists.begin(), playlists.end(), [](const auto& a, const auto& b) {
            return std::tie(a.name,a.owner,a.id) < std::tie(b.name,b.owner,b.id);
        });
        for (size_t i = 0; i < playlists.size(); ++i) {
            const auto& playlist = playlists[i];
            auto label = wide(playlist.name);
            if ((i && playlists[i-1].name == playlist.name) || (i+1 < playlists.size() && playlists[i+1].name == playlist.name))
                label += L" (" + wide(playlist.owner.empty() ? playlist.id : playlist.owner) + L")";
            AppendMenuW(child, MF_STRING, next++, literalCaption(std::move(label)).c_str());
        }
        if (playlists.empty()) AppendMenuW(child, MF_GRAYED, 0, literalCaption(empty).c_str());
        AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(child), title);
    };
    submenu(L"Add to server playlist", choices.destinations,
            choices.destinationError.empty() ? L"No editable playlists" : choices.destinationError);
    const UINT firstContaining = next;
    if (context.ids.size() == 1)
        submenu(L"Playlists containing this song", choices.containing,
                choices.lookupError.empty() ? L"No playlists contain this song" : choices.lookupError);
    MLSKINNEDPOPUP popup{};
    popup.cbSize = sizeof(popup);
    popup.hmenu = menu;
    popup.hwnd = hwnd;
    popup.fuFlags = TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON;
    popup.x = context.point.x;
    popup.y = context.point.y;
    popup.skinStyle = SMS_USESKINFONT;
    const auto owner = hwnd;
    const UINT chosen = hostLibrary.popup(popup);
    DestroyMenu(menu);
    if (!chosen || chosen >= next || !app || app->activeView != owner ||
        reinterpret_cast<View*>(GetWindowLongPtrW(owner, DWLP_USER)) != this || !sameSelection()) return;
    if (chosen >= firstContaining) {
        const auto& playlist = choices.containing.at(chosen - firstContaining);
        enterCollection({BrowseKind::playlistTracks, playlist.id, playlist.name, context.server}, context.control == list ? context.row : -1);
        return;
    }
    if (app->playlistAppend.valid()) { setStatus("A server playlist edit is already in progress."); return; }
    app->playlistAppendView = hwnd;
    app->playlistAppend = std::async(std::launch::async, [service = app.get(), context = std::move(context),
                                                         playlist = std::move(choices.destinations.at(chosen - 1))] {
        auto account = service->store.server(context.server);
        if (!service->store.networkAvailable(account.id) || account.connectionRevision != context.revision)
            throw Error("The server connection changed. Open the playlist menu again.");
        auto api = service->http.connect(account);
        size_t added;
        try { added = api->appendPlaylistTracks(playlist.id, context.ids); }
        catch (...) {
            // A lost reply may follow a successful append. Refresh, but never replay it.
            service->catalog.playlistSaved(account.id, playlist.id);
            throw;
        }
        service->catalog.playlistSaved(account.id, playlist.id);
        return "Added " + std::to_string(added) + (added == context.ids.size() ? "" : " of " + std::to_string(context.ids.size())) +
            (context.ids.size() == 1 ? " track to " : " tracks to ") + playlist.name + ".";
    });
    setStatus("Adding to server playlist...");
}

std::optional<BrowseLocation> View::sharingTarget() const {
    const bool preview = hasPreview() && previewFocus;
    const HWND control = preview ? GetDlgItem(hwnd, IDC_RESULTS) : list;
    if (ListView_GetSelectedCount(control) != 1) return {};
    const int row = ListView_GetNextItem(control, -1, LVNI_SELECTED);
    if (row < 0 || row >= (preview ? previewCount() : rowCount())) return {};
    BrowseLocation target;
    if (preview || showTracks()) {
        const auto& track = preview ? previewAt(row) : trackAt(row);
        target = {BrowseKind::song, track.id, track.title, track.server};
    } else {
        target = itemAt(row).target;
        if (target.kind != BrowseKind::albumTracks && target.kind != BrowseKind::artistAlbums &&
            target.kind != BrowseKind::playlistTracks && target.kind != BrowseKind::song) return {};
    }
    if (target.id.empty() || localLocation(target) || !app->store.networkAvailable(target.server)) return {};
    for (const auto& account : servers)
        if (account.id == target.server && account.isNavidrome() && app->catalog.sharingEnabled(account)) return target;
    return {};
}

void View::popup(int button) {
    const auto scopes = button == IDC_SOURCE_MENU ? searchScopes(servers, !radio()) : std::vector<SearchScope>{};
    const auto share = button == IDC_VIEW_OPTIONS ? sharingTarget() : std::nullopt;
    HMENU menu = CreatePopupMenu();
    if (!menu) return;
    std::vector<SortChoice> menuSorts;
    if (button == IDC_CACHE_MENU) {
        AppendMenuW(menu, MF_STRING, IDC_KEEP_OFFLINE, L"Keep offline");
        AppendMenuW(menu, MF_STRING, IDC_UNPIN, L"Unpin");
    } else if (button == IDC_SORT_MENU) {
        menuSorts = sortChoices(sourceKind());
        for (const auto& field : viewFields(sourceKind(), customTags))
            if (customTagField(field.key)) menuSorts.push_back({field.key, field.label});
        const auto& choices = menuSorts;
        for (size_t i = 0; i < choices.size(); ++i) {
            const bool active = std::string_view(choices[i].key) == order.key;
            AppendMenuW(menu, MF_STRING | (active ? MF_CHECKED : 0), sortCommand + i, literalCaption(choices[i].label).c_str());
        }
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        if (std::string_view(order.key) != "sequence" && std::string_view(order.key) != "random")
            AppendMenuW(menu, MF_STRING | (descending ? MF_CHECKED : 0), directionCommand, L"Descending");
    } else if (button == IDC_VIEW_OPTIONS) {
        auto option = [&](int id, const wchar_t* label, bool checked = false) {
            AppendMenuW(menu, MF_STRING | (checked ? MF_CHECKED : 0), id, label);
        };
        if (share) {
            AppendMenuW(menu, app->sharingLink.valid() ? MF_GRAYED : MF_STRING, IDC_CREATE_SHARING_LINK, L"Create sharing link");
            AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        }
        if (sources.size() == 1 && selected()) {
            auto flags = app->store.networkAvailable(currentServer) ? MF_STRING : MF_GRAYED;
            AppendMenuW(menu, flags, IDC_SAVED_QUEUE, L"Saved Play &Queue...");
            if (selected()->isNavidrome()) {
                AppendMenuW(menu, flags, IDC_SERVER_ADMIN, L"Server &Administration...");
                AppendMenuW(menu, flags, IDC_USER_ACCESS, L"&Users and Library Access...");
                AppendMenuW(menu, flags, IDC_SHARE_MANAGER, L"Share &Management...");
                if (!radio()) AppendMenuW(menu, flags, IDC_JUKEBOX, L"&Jukebox...");
                AppendMenuW(menu, flags, IDC_MISSING_TRACKS, L"&Missing Tracks...");
            }
            AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        }
        if (location.kind == BrowseKind::playlists && !playlistAccounts().empty()) {
            const bool online = !app->store.offlineMode();
            AppendMenuW(menu, online ? MF_STRING : MF_GRAYED, IDC_NEW_PLAYLIST, L"New playlist...");
            const auto* ordinary = selectedPlaylist();
            AppendMenuW(menu, online && ordinary && !selectedPlaylist(true) && !playlistAccounts(ordinary->target.server).empty()
                ? MF_STRING : MF_GRAYED, IDC_EDIT_PLAYLIST, L"Edit playlist...");
            AppendMenuW(menu, online ? MF_STRING : MF_GRAYED, IDC_NEW_SMART_PLAYLIST, L"New smart playlist...");
            AppendMenuW(menu, online && selectedPlaylist(true) ? MF_STRING : MF_GRAYED,
                        IDC_EDIT_SMART_PLAYLIST, L"Edit smart playlist...");
            AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        }
        if (location.kind == BrowseKind::playlists) {
            if (HMENU visibility = CreatePopupMenu()) {
                const auto* item = selectedPlaylist();
                const bool available = item && !selectedPlaylist(true) && !app->playlistVisibilitySave.valid() &&
                    app->store.networkAvailable(item->target.server);
                AppendMenuW(visibility, MF_STRING, IDC_PLAYLIST_PRIVATE, L"Private");
                AppendMenuW(visibility, MF_STRING, IDC_MAKE_PLAYLIST_PUBLIC, L"Public");
                if (item) {
                    const auto state = item->metadata.tags.find("playlistPublic");
                    if (state != item->metadata.tags.end())
                        CheckMenuRadioItem(visibility, IDC_PLAYLIST_PRIVATE, IDC_MAKE_PLAYLIST_PUBLIC,
                            state->second == "1" ? IDC_MAKE_PLAYLIST_PUBLIC : IDC_PLAYLIST_PRIVATE, MF_BYCOMMAND);
                }
                AppendMenuW(menu, MF_POPUP | (available ? 0 : MF_GRAYED),
                            reinterpret_cast<UINT_PTR>(visibility), L"Playlist visibility");
                AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
            }
        }
        if (location.kind == BrowseKind::albums) {
            const bool covers = options.mode == ViewMode::covers && options.albumArt && options.musicPreset.empty();
            option(IDC_ALBUM_AUTO, L"Automatic album layout", options.automaticAlbumLayout);
            option(IDC_ALBUM_GRID, L"Album covers", covers && !options.automaticAlbumLayout && !options.albumResults);
            option(IDC_ALBUM_SPLIT, L"Album covers with track list", covers && !options.automaticAlbumLayout && options.albumResults);
            if (!options.previousAlbumLayout.empty()) option(IDC_ALBUM_UNDO, L"Undo album layout change");
            AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        }
        if (auto layouts = CreatePopupMenu()) {
            const wchar_t* labels[] = {L"Automatic", L"Traditional", L"Touch"};
            for (size_t i = 0; i < std::size(inputLayouts); ++i)
                AppendMenuW(layouts, MF_STRING | (inputLayout == inputLayouts[i] ? MF_CHECKED : 0),
                            inputLayoutCommand + i, labels[i]);
            AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(layouts), L"Input layout");
        }
        if (touch && !radio()) {
            if (!showTracks()) AppendMenuW(menu, IsWindowEnabled(GetDlgItem(hwnd, IDC_OPEN)) ? MF_STRING : MF_GRAYED,
                                           IDC_OPEN, L"Open selection");
            const UINT flags = IsWindowEnabled(GetDlgItem(hwnd, IDC_CACHE_MENU)) ? MF_STRING : MF_GRAYED;
            AppendMenuW(menu, flags, IDC_KEEP_OFFLINE, L"Keep offline");
            AppendMenuW(menu, flags, IDC_UNPIN, L"Unpin");
            AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        }
        if (!radio()) option(IDC_EDIT_VIEW, L"Edit view mode...\tF2");
        if (auto modes = radio() ? nullptr : CreatePopupMenu()) {
            AppendMenuW(modes, MF_STRING, IDC_SIMPLE, L"Simple List View");
            AppendMenuW(modes, MF_STRING, IDC_COVERS, L"Album Cover View");
            AppendMenuW(modes, MF_STRING, IDC_FILTERED, L"Filtered View");
            CheckMenuRadioItem(modes, IDC_SIMPLE, IDC_FILTERED, filtered() ? IDC_FILTERED :
                options.mode == ViewMode::covers ? IDC_COVERS : IDC_SIMPLE, MF_BYCOMMAND);
            AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(modes), L"View mode");
        }
        option(IDC_SEARCH, radio() ? L"Refresh stations\tF5" : L"Refresh view metadata\tF5");
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        if (filtered()) {
            auto fields = filterFields(location.kind, customTags);
            for (size_t i = 0; i < options.filters.size(); ++i) {
                auto label = std::wstring(L"Edit \"") + findColumn(fields, options.filters[i])->label + L"\" filter columns...";
                option(IDC_EDIT_FILTER_FIRST + static_cast<int>(i), literalCaption(label).c_str());
            }
            option(IDC_RESULT_ART, L"Display results using album art", options.resultArt);
            option(IDC_FILTERS_RIGHT, L"Show results to the right of the filter panes", options.filtersRight);
        }
        if (options.mode == ViewMode::covers)
            option(IDC_RESULT_ART, L"Display results using album art", options.albumArt);
        if (options.mode == ViewMode::covers && supportsPreview()) {
            option(IDC_ALBUM_RESULTS, L"Show the album selection results", hasPreview());
            if (hasPreview())
                option(IDC_ALBUMS_RIGHT, L"Show results to the right of the album art", options.albumsRight);
        }
        if (showTiles()) {
            AppendMenuW(menu, MF_STRING | (options.coverTitles ? MF_CHECKED : 0) | (options.coverDetails ? MF_GRAYED : 0),
                        IDC_COVER_TITLES, L"Show album title below album art");
            option(IDC_COVER_DETAILS, L"Show details beside album art", options.coverDetails);
            if (options.coverDetails) option(IDC_COVER_COLUMNS, L"Edit album art columns...");
            if (HMENU sizes = CreatePopupMenu()) {
                for (size_t i = 0; i < std::size(coverSizes); ++i) {
                    const int size = coverSizes[i];
                    auto label = size ? std::to_wstring(size) + L" px" :
                        L"Automatic (" + std::to_wstring(automaticCoverSize()) + L" px)";
                    AppendMenuW(sizes, MF_STRING | (size == preferredCoverSize ? MF_CHECKED : 0),
                                coverSizeCommand + i, label.c_str());
                }
                if (std::find(std::begin(coverSizes), std::end(coverSizes), preferredCoverSize) == std::end(coverSizes)) {
                    const auto label = std::to_wstring(preferredCoverSize) + L" px";
                    AppendMenuW(sizes, MF_STRING | MF_CHECKED, IDC_EDIT_VIEW, label.c_str());
                }
                AppendMenuW(sizes, MF_STRING, IDC_EDIT_VIEW, L"Custom size...");
                AppendMenuW(menu, MF_POPUP,
                            reinterpret_cast<UINT_PTR>(sizes), L"Cover size");
            }
        }
        if (options.mode == ViewMode::covers && !showTiles() && hasPreview())
            option(IDC_COVER_COLUMNS, L"Edit album columns...");
        if (!showTiles() || hasPreview())
            option(IDC_EDIT_COLUMNS, filtered() || hasPreview() ? L"Edit results columns..." : L"Edit view columns...");
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(menu, MF_STRING | (app->store.offlineMode() ? MF_CHECKED : 0), IDC_OFFLINE, L"Work offline");
        if (!hostLibrary.nativeControls()) option(IDC_SERVER_SETTINGS, L"Server settings...");
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(menu, MF_STRING, IDC_ABOUT, L"&About " TS_PRODUCT_NAME_W L"...");
    } else {
        AppendMenuW(menu, MF_STRING | (app->sourceServers.empty() ? MF_CHECKED : 0), allServersCommand, L"<All>");
        UINT choice = allServersCommand + 1;
        for (const auto& scope : scopes) {
            auto label = literalCaption(scope.menuLabel());
            AppendMenuW(menu, MF_STRING | (app->sourceServers.count(scope.server) && app->sourceLibrary == scope.library ? MF_CHECKED : 0),
                        choice++, label.c_str());
        }
    }
    RECT anchor{};
    GetWindowRect(GetDlgItem(hwnd, button), &anchor);
    MLSKINNEDPOPUP popup{};
    popup.cbSize = sizeof(popup);
    popup.hmenu = menu;
    popup.hwnd = hwnd;
    popup.fuFlags = TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON |
        (button == IDC_CACHE_MENU ? TPM_LEFTALIGN | TPM_BOTTOMALIGN : TPM_RIGHTALIGN);
    popup.x = button == IDC_CACHE_MENU ? anchor.left : anchor.right;
    popup.y = button == IDC_CACHE_MENU ? anchor.top : anchor.bottom;
    popup.skinStyle = SMS_USESKINFONT;
    const HWND owner = hwnd;
    const UINT chosen = hostLibrary.popup(popup);
    DestroyMenu(menu);
    // Permission notifications can replace this view while the popup pumps messages.
    if (!app || app->activeView != owner || reinterpret_cast<View*>(GetWindowLongPtrW(owner, DWLP_USER)) != this) return;
    if (chosen == IDC_CREATE_SHARING_LINK) {
        const auto current = sharingTarget();
        if (!current || !share || current->server != share->server || current->kind != share->kind ||
            current->id != share->id) return;
    }
    if (button == IDC_SOURCE_MENU && chosen > allServersCommand) {
        const auto index = chosen - allServersCommand - 1;
        if (index < scopes.size()) {
            const auto& scope = scopes[index];
            selectSources(category, {scope.server}, scope.server, scope.library);
        }
    } else if (button == IDC_SORT_MENU && chosen >= sortCommand && chosen - sortCommand < menuSorts.size()) {
        const auto& choice = menuSorts[chosen - sortCommand];
        chooseOrder(choice, choice.descending);
    } else if (chosen) command(chosen, 0);
}

void View::command(int id, int notification) {
    if (id == IDC_SERVER_SETTINGS) { configure(hwnd, app->selectedServer); return; }
    if (servers.empty()) return;
    if (id >= IDC_CHOOSE_COLUMNS && id < IDC_CHOOSE_COLUMNS + 5) {
        RECT anchor{};
        GetWindowRect(GetDlgItem(hwnd,id), &anchor);
        chooseColumns(id - IDC_CHOOSE_COLUMNS, {anchor.right,anchor.bottom});
        return;
    }
    if (id >= static_cast<int>(allServersCommand)) {
        const auto index = static_cast<size_t>(id - allServersCommand);
        if (!index) selectSources(category, {});
        else {
            const auto scopes = searchScopes(servers, !radio());
            if (index <= scopes.size()) {
                const auto& scope = scopes[index - 1];
                selectSources(category, {scope.server}, scope.server, scope.library);
            }
        }
        return;
    }
    const auto& choices = sortChoices(sourceKind());
    if (id >= inputLayoutCommand && static_cast<size_t>(id - inputLayoutCommand) < std::size(inputLayouts)) {
        inputLayout = inputLayouts[id - inputLayoutCommand];
        app->store.saveInputLayout(inputLayout);
        touch = wantsTouch();
        changePresentation();
        updateSelection();
        return;
    }
    if (id >= coverSizeCommand && static_cast<size_t>(id - coverSizeCommand) < std::size(coverSizes)) {
        setCoverSize(coverSizes[id - coverSizeCommand]);
        return;
    }
    if (id >= sortCommand && static_cast<size_t>(id - sortCommand) < choices.size()) {
        const auto& choice = choices[id - sortCommand];
        chooseOrder(choice, choice.descending);
        return;
    }
    switch (id) {
    case directionCommand: chooseOrder(order, !descending); break;
    case IDC_CREATE_SHARING_LINK: {
        auto target = sharingTarget();
        if (!target || app->sharingLink.valid()) break;
        auto account = app->store.server(target->server);
        if (!account.isNavidrome() || !app->catalog.sharingEnabled(account)) break;
        app->sharingLink = std::async(std::launch::async,
            [service = app.get(), account = std::move(account), id = std::move(target->id)] {
                return service->http.connect(account)->createSharingLink(id);
            });
        break;
    }
    case IDC_SAVED_QUEUE:
        if (sources.size() == 1 && selected() && app->store.networkAvailable(currentServer))
            app->queueWindows[currentServer].open(plugin.hwndWinampParent, hwnd, plugin.hDllInstance, hostLibrary, hostPlayer, app->store, app->http, app->playback, *selected());
        break;
    case IDC_MISSING_TRACKS:
        if (sources.size() == 1 && selected() && selected()->isNavidrome() && app->store.networkAvailable(currentServer))
            app->missingWindows[currentServer].open(plugin.hwndWinampParent, hwnd, plugin.hDllInstance, hostLibrary, app->store, app->http, app->catalog, *selected());
        break;
    case IDC_SHARE_MANAGER:
        if (sources.size() == 1 && selected() && selected()->isNavidrome() && app->store.networkAvailable(currentServer))
            app->shareWindows[currentServer].open(plugin.hwndWinampParent, hwnd, plugin.hDllInstance, hostLibrary, app->store, app->http, *selected());
        break;
    case IDC_SERVER_ADMIN:
        if (sources.size() == 1 && selected() && selected()->isNavidrome() && app->store.networkAvailable(currentServer))
            app->scanWindows[currentServer].open(plugin.hwndWinampParent, hwnd, plugin.hDllInstance, hostLibrary, app->store, app->http, *selected());
        break;
    case IDC_USER_ACCESS:
        if (sources.size() == 1 && selected() && selected()->isNavidrome() && app->store.networkAvailable(currentServer))
            app->userWindows[currentServer].open(plugin.hwndWinampParent, hwnd, plugin.hDllInstance, hostLibrary, app->store, app->http, *selected());
        break;
    case IDC_JUKEBOX: {
        if (radio() || sources.size() != 1 || !selected() || !selected()->isNavidrome() || !app->store.networkAvailable(currentServer)) break;
        JukeboxSelection items;
        if (showTracks() || groupedAlbums() || (hasPreview() && previewFocus)) {
            for (const auto& track : selection()) {
                if (track.server != currentServer) return;
                items.songs.push_back(track.id);
            }
        } else {
            items.collections = selectedTargets();
            for (const auto& target : items.collections) if (target.server != currentServer) return;
        }
        app->jukebox.open(hwnd, plugin.hDllInstance, hostLibrary, app->store, app->http, *selected(), std::move(items));
        break;
    }
    case IDC_PLAYLIST_PRIVATE: case IDC_MAKE_PLAYLIST_PUBLIC: {
        const auto* item = selectedPlaylist();
        if (!item || selectedPlaylist(true) || app->playlistVisibilitySave.valid() ||
            !app->store.networkAvailable(item->target.server)) break;
        auto profile = app->store.server(item->target.server);
        app->playlistVisibilitySave = std::async(std::launch::async,
            [service = app.get(), profile = std::move(profile), playlist = item->target.id, visible = id == IDC_MAKE_PLAYLIST_PUBLIC] {
                service->http.connect(profile)->setPlaylistPublic(playlist, visible);
                service->catalog.playlistSaved(profile.id, playlist);
            });
        break;
    }
    case IDC_NEW_PLAYLIST: case IDC_EDIT_PLAYLIST: {
        if (location.kind != BrowseKind::playlists || app->store.offlineMode()) break;
        auto item = id == IDC_EDIT_PLAYLIST ? selectedPlaylist() : nullptr;
        if (id == IDC_EDIT_PLAYLIST && (!item || selectedPlaylist(true))) break;
        auto profiles = playlistAccounts(item ? item->target.server : 0);
        if (!profiles.empty())
            app->playlistEditor.open(plugin.hwndWinampParent, hwnd, plugin.hDllInstance, hostLibrary, app->store,
                                     app->http, app->catalog, std::move(profiles), item ? item->target.id : std::string{});
        break;
    }
    case IDC_NEW_SMART_PLAYLIST: case IDC_EDIT_SMART_PLAYLIST: {
        if (location.kind != BrowseKind::playlists || app->store.offlineMode()) break;
        const auto* item = id == IDC_EDIT_SMART_PLAYLIST ? selectedPlaylist(true) : nullptr;
        if (id == IDC_EDIT_SMART_PLAYLIST && !item) break;
        const auto accounts = playlistAccounts(item ? item->target.server : 0);
        const auto playlistId = item ? item->target.id : std::string{};
        if (auto saved = editSmartPlaylist(hwnd, plugin.hDllInstance, hostLibrary, app->store, app->http, accounts, playlistId))
            app->catalog.playlistSaved(saved->server, saved->id);
        break;
    }
    case IDC_SORT_MENU: case IDC_VIEW_OPTIONS: case IDC_SOURCE_MENU: case IDC_CACHE_MENU: popup(id); break;
    case IDC_ABOUT: app->about.open(plugin.hwndWinampParent, hwnd, plugin.hDllInstance, hostLibrary); break;
    case IDC_QUERY:
        if (notification == EN_CHANGE) SetTimer(hwnd, searchTimer, 300, nullptr);
        break;
    case IDC_SEARCH: {
        if (query != getText(hwnd, IDC_QUERY)) { searchChanged(); break; }
        if (radio()) { startSearch(); break; }
        auto request = location;
        request.kind = sourceKind();
        for (const auto& source : sources) app->catalog.request(source.server, request, true);
        break;
    }
    case IDC_OFFLINE:
        app->store.setOfflineMode(!app->store.offlineMode());
        app->wakeMaintenance(true);
        startSearch();
        break;
    case IDC_BACK: back(); break;
    case IDC_OPEN: activate(ListView_GetNextItem(list, -1, LVNI_SELECTED)); break;
    case IDC_EDIT_VIEW: case IDC_SIMPLE: case IDC_COVERS: case IDC_FILTERED:
    case IDC_ALBUM_AUTO: case IDC_ALBUM_GRID: case IDC_ALBUM_SPLIT: case IDC_ALBUM_UNDO:
    case IDC_EDIT_COLUMNS: case IDC_EDIT_FILTER_FIRST: case IDC_EDIT_FILTER_FIRST + 1: case IDC_EDIT_FILTER_FIRST + 2:
    case IDC_ALBUM_RESULTS: case IDC_ALBUMS_RIGHT: case IDC_FILTERS_RIGHT: case IDC_RESULT_ART:
    case IDC_COVER_TITLES: case IDC_COVER_DETAILS: case IDC_COVER_COLUMNS:
        configureView(id); break;
    case IDC_PLAY: play(false); break;
    case IDC_ENQUEUE: play(true); break;
    case IDC_KEEP_OFFLINE: cache(true); break;
    case IDC_UNPIN: cache(false); break;
    }
}

void View::setCoverSize(int size) {
    if (size == preferredCoverSize) return;
    app->store.saveCoverSize(size);
    preferredCoverSize = size;
    const int pixels = coverPixels();
    if (pixels == tileSize) return;
    const auto anchor = visibleTileRows();
    tileSize = pixels;
    resetImages();
    changePresentation();
    if (anchor.count()) ListView_EnsureVisible(list, anchor.first, FALSE);
    scheduleArtwork();
}

void View::configureView(int id) {
    if (radio() && id == IDC_EDIT_VIEW) id = IDC_EDIT_COLUMNS;
    if (radio() && id != IDC_EDIT_COLUMNS) return;
    ViewEditorHost host{plugin.hDllInstance, skinWindow};
    auto next = options;
    auto editColumns = [&](int pane, const std::wstring& caption, const Columns& fields,
                           const std::vector<std::string>& defaults, std::vector<std::string>& stored) {
        auto& policy = next.columnPolicies[reportKey(pane)];
        if (!policy.automatic || (id == IDC_COVER_COLUMNS && showTiles()))
            return editLibraryColumns(host, hwnd, caption, fields, defaults, stored);

        const auto context = reportContext(pane);
        auto priority = reports[pane].defaultPriority(fields, context);
        auto visible = reports[pane].visibleSettings();
        auto defaultChecks = reports[pane].defaultVisible(fields, context);
        return editLibraryColumns(host, hwnd, caption, fields, priority, visible, &policy, defaultChecks);
    };
    int size = preferredCoverSize;
    if (id >= IDC_ALBUM_AUTO && id <= IDC_ALBUM_UNDO) {
        if (location.kind != BrowseKind::albums) return;
        if (id == IDC_ALBUM_UNDO) {
            if (next.previousAlbumLayout.empty()) return;
            auto prior = readViewOptions(location.kind, decodeSortTags(next.previousAlbumLayout), false);
            next.mode = prior.mode;
            next.albumArt = prior.albumArt;
            next.albumResults = prior.albumResults;
            next.automaticAlbumLayout = prior.automaticAlbumLayout;
            next.musicPreset = prior.musicPreset;
            next.albumsRight = prior.albumsRight;
            next.splitPercent = prior.splitPercent;
            next.previousAlbumLayout.clear();
        } else {
            next.mode = ViewMode::covers;
            next.musicPreset.clear();
            next.albumArt = true;
            next.albumResults = id == IDC_ALBUM_SPLIT;
            next.automaticAlbumLayout = id == IDC_ALBUM_AUTO;
            if (next.mode == options.mode && next.albumArt == options.albumArt &&
                next.albumResults == options.albumResults && next.automaticAlbumLayout == options.automaticAlbumLayout &&
                options.musicPreset.empty()) return;
            next.previousAlbumLayout = albumLayoutSnapshot();
        }
    } else if (id == IDC_EDIT_VIEW) {
        if (!editLibraryView(host, hwnd, location.kind, supportsPreview(), next, size, filterFields(location.kind, customTags))) return;
    } else if (id == IDC_EDIT_COLUMNS || id == IDC_COVER_COLUMNS) {
        bool songs = showTracks() || (hasPreview() && id == IDC_EDIT_COLUMNS);
        auto kind = songs ? BrowseKind::tracks : groupedAlbums() ? BrowseKind::albums : location.kind;
        const int pane = hasPreview() && id == IDC_EDIT_COLUMNS ? 1 : 0;
        if (!editColumns(pane, id == IDC_COVER_COLUMNS ? L"Edit Album Art Columns" :
            hasPreview() || filtered() ? L"Edit Results Columns" : L"Edit View Columns",
            viewFields(kind, customTags), songs ? defaultTrackColumns(location.kind, options.mode) : defaultColumns(kind),
            songs ? next.trackColumns : next.itemColumns)) return;
    } else if (id >= IDC_EDIT_FILTER_FIRST && id < IDC_EDIT_FILTER_FIRST + 3) {
        size_t pane = id - IDC_EDIT_FILTER_FIRST;
        if (pane >= next.filters.size()) return;
        auto fields = filterFields(location.kind, customTags);
        const auto& key = next.filters[pane];
        auto label = findColumn(fields, key)->label;
        if (!editColumns(2 + pane, std::wstring(L"Edit ") + label + L" Filter Columns",
                summaryFields(label), defaultSummaryColumns(key), next.filterColumns[key])) return;
    } else switch (id) {
    case IDC_SIMPLE: next.mode = ViewMode::list; break;
    case IDC_COVERS: next.mode = ViewMode::covers; next.albumArt = true; break;
    case IDC_FILTERED: next.mode = ViewMode::filtered; break;
    case IDC_ALBUM_RESULTS: next.albumResults = !hasPreview(); break;
    case IDC_ALBUMS_RIGHT: next.albumsRight = !previewRight(); next.albumResults = true; break;
    case IDC_FILTERS_RIGHT: next.filtersRight = !next.filtersRight; break;
    case IDC_RESULT_ART:
        if (next.mode == ViewMode::covers) next.albumArt = !next.albumArt;
        else next.resultArt = !next.resultArt;
        break;
    case IDC_COVER_TITLES: next.coverTitles = !next.coverTitles; break;
    case IDC_COVER_DETAILS: next.coverDetails = !next.coverDetails; break;
    }
    if (id == IDC_SIMPLE || id == IDC_COVERS || id == IDC_FILTERED || id == IDC_RESULT_ART ||
        id == IDC_ALBUM_RESULTS || id == IDC_ALBUMS_RIGHT || (id == IDC_EDIT_VIEW &&
        (next.mode != options.mode || next.albumArt != options.albumArt || next.albumResults != options.albumResults ||
         next.albumsRight != options.albumsRight ||
         next.musicPreset != options.musicPreset))) next.automaticAlbumLayout = false;
    for (const auto& field : next.filters) {
        next.filterColumns.try_emplace(field, defaultSummaryColumns(field));
        next.columnPolicies.try_emplace("filter." + field);
    }
    const bool newPreset = next.musicPreset != options.musicPreset;
    const bool reload = next.mode != options.mode || newPreset;
    if (next.mode != options.mode && next.trackColumns == defaultTrackColumns(location.kind, options.mode))
        next.trackColumns = defaultTrackColumns(location.kind, next.mode);
    if (next.mode != options.mode && next.mode == ViewMode::covers && id != IDC_ALBUM_UNDO) next.albumArt = true;
    const bool refilter = !reload && filtered() && next.filters != options.filters;
    const bool wasPreview = hasPreview();
    if (reload) {
        const auto source = sourceKind(next);
        for (const auto& preset : musicPresets(location.kind)) {
            if (!newPreset || preset.key != next.musicPreset || !preset.sort) continue;
            const auto saved = std::string("-") + preset.sort;
            if (source == location.kind) app->store.saveBrowseOrder(source, saved);
            else next.trackSort = saved;
        }
        app->store.saveViewSettings(location.kind, writeViewOptions(location.kind, next));
        readList(std::move(next));
    } else {
        options = std::move(next);
        saveOptions();
        if (wasPreview && !hasPreview()) {
            clearPreview();
            if (!projecting) { app->submitDetails(hwnd, {}); detailsPending = false; }
        }
        if (refilter) {
            reports = {};
            filterSelection = {};
            fillingFilters = true;
            for (int i = 0; i < 3; ++i) ListView_SetItemCount(GetDlgItem(hwnd, IDC_FILTER_FIRST + i), 0);
            fillingFilters = false;
            project();
        }
        changePresentation();
        updateSelection();
    }
    setCoverSize(size);
}

void CALLBACK View::dividerMoved(HWND divider, INT position, LPARAM param) {
    auto& view = *reinterpret_cast<View*>(param);
    const bool vertical = GetDlgCtrlID(divider) == IDC_DIVIDER_V;
    const int start = vertical ? view.paneBounds.left : view.paneBounds.top;
    const int length = (vertical ? view.paneBounds.right : view.paneBounds.bottom) - start;
    if (length <= 0) return;
    if (hostLibrary.nativeControls()) {
        POINT cursor{};
        if (!GetCursorPos(&cursor) || !ScreenToClient(view.hwnd, &cursor)) return;
        position = vertical ? cursor.x : cursor.y;
    }
    const int percent = std::clamp(MulDiv(position - start, 100, length), 15, 85);
    if (percent == view.options.splitPercent) return;
    if (view.options.automaticAlbumLayout && view.hasPreview()) {
        view.options.previousAlbumLayout = view.albumLayoutSnapshot();
        view.options.automaticAlbumLayout = false;
        view.options.albumResults = true;
        view.options.albumsRight = false;
    }
    view.options.splitPercent = percent;
    const bool dragging = GetCapture() == divider &&
                          (view.panePreview.visible() || view.panePreview.present(view.hwnd, view.paneBounds));
    RECT client{};
    GetClientRect(view.hwnd, &client);
    if (view.narrowAlbums != view.useNarrowAlbums(client.right)) view.changePresentation();
    else view.layoutPanes(start + MulDiv(length, percent, 100), dragging);
    SetTimer(view.hwnd, splitTimer, 200, nullptr);
}

void View::finishDividerDrag() {
    if (!panePreview.visible()) return;
    RedrawWindow(hwnd, &paneBounds, nullptr, RDW_INVALIDATE | RDW_FRAME | RDW_ERASE | RDW_ALLCHILDREN | RDW_UPDATENOW);
    panePreview.close();
}

// Wrap with the skin font. Explicit line breaks keep the static control's paint and measured height in sync.
std::wstring wrapParagraph(HDC dc, std::wstring_view paragraph, int preferredWidth, int availableWidth) {
    if (paragraph.empty()) return {};
    TEXTMETRICW font{};
    GetTextMetricsW(dc, &font);
    const int em = std::max(1L, font.tmHeight - font.tmInternalLeading);
    const int width = std::max(1, std::min(preferredWidth, availableWidth - em / 2));
    const int minimumTail = std::min(width, 8 * em);
    std::vector<int> advances(paragraph.size());
    SIZE extent{};
    GetTextExtentExPointW(dc, paragraph.data(), static_cast<int>(paragraph.size()), INT_MAX, nullptr, advances.data(), &extent);
    if (extent.cx <= width) return std::wstring(paragraph);
    auto pixels = [&](size_t start, size_t end) { return advances[end - 1] - (start ? advances[start - 1] : 0); };
    struct Word { size_t start, end; };
    std::vector<Word> words;
    for (size_t start = paragraph.find_first_not_of(L" "); start != paragraph.npos;) {
        size_t end = paragraph.find(L' ', start);
        if (end == paragraph.npos) end = paragraph.size();
        // A single unbroken name can be wider than the pane.
        while (pixels(start, end) > width && end - start > 1) {
            const int limit = (start ? advances[start - 1] : 0) + width;
            const auto fit = std::upper_bound(advances.begin() + start, advances.begin() + end, limit);
            const size_t split = std::max(start + 1, static_cast<size_t>(fit - advances.begin()));
            words.push_back({start, split});
            start = split;
        }
        words.push_back({start, end});
        start = paragraph.find_first_not_of(L" ", end);
    }
    // Prefer a readable last line, then the fewest lines, then the most even widths.
    struct Break { int tailShortfall, lines; std::int64_t unevenness; size_t next; };
    std::vector<Break> breaks(words.size() + 1);
    for (size_t i = words.size(); i-- > 0;) {
        auto& best = breaks[i];
        best.tailShortfall = INT_MAX;
        for (size_t j = i + 1; j <= words.size(); ++j) {
            const int used = pixels(words[i].start, words[j - 1].end);
            if (used > width && j > i + 1) break;
            const auto& following = breaks[j];
            const int shortfall = j == words.size() ? std::max(0, minimumTail - used) : following.tailShortfall;
            const auto spare = static_cast<std::int64_t>(width) - used;
            const Break choice{shortfall, following.lines + 1, following.unevenness + spare * spare, j};
            if (std::tie(choice.tailShortfall, choice.lines, choice.unevenness) <
                std::tie(best.tailShortfall, best.lines, best.unevenness)) best = choice;
        }
    }
    std::wstring result;
    for (size_t i = 0; i < words.size(); i = breaks[i].next) {
        if (i) result += L"\r\n";
        result.append(paragraph.substr(words[i].start, words[breaks[i].next - 1].end - words[i].start));
    }
    return result;
}

void layoutWelcome(HWND hwnd, int width, int height) {
    const HWND label = GetDlgItem(hwnd, IDC_WELCOME_TEXT);
    HDC dc = GetDC(label);
    auto previous = SelectObject(dc, reinterpret_cast<HFONT>(SendMessageW(label, WM_GETFONT, 0, 0)));
    TEXTMETRICW metrics{};
    GetTextMetricsW(dc, &metrics);
    const int line = std::max(1L, metrics.tmHeight);
    const int inset = std::min(line / 2, width / 4);
    const int dpi = windowDpi(hwnd);
    const int margin = std::max(1, MulDiv(3, dpi, 96));
    const HWND back = GetDlgItem(hwnd, IDC_BACK);
    const int backWidth = std::max(MulDiv(52, dpi, 96),
        hostLibrary.nativeControls() ? static_cast<int>(LOWORD(MLSkinnedButton_GetIdealSize(back, nullptr))) : 0);
    const int backHeight = std::max(MulDiv(20, dpi, 96), line + margin * 2);
    const bool showBack = width >= backWidth + 2 * margin && height >= backHeight + 2 * margin;
    SetWindowPos(back, nullptr, margin, margin, backWidth, backHeight,
                 SWP_NOACTIVATE | SWP_NOZORDER | (showBack ? SWP_SHOWWINDOW : SWP_HIDEWINDOW));
    const int top = showBack ? backHeight + 2 * margin : line / 4;
    const int available = std::max(1, width - 2 * inset);
    int y = top;
    const int buttons[] = {IDC_IMPORT_BACKUP, IDC_ADD_SERVER, IDC_DISABLE_PLUGIN};
    int minButtonWidth = 0;
    for (int id : buttons) {
        const auto caption = dialogText(hwnd, id);
        RECT text{};
        DrawTextW(dc, caption.c_str(), -1, &text, DT_CALCRECT | DT_SINGLELINE);
        minButtonWidth = std::max(minButtonWidth, static_cast<int>(text.right) + line);
    }
    const int gap = std::max(1, MulDiv(7, dpi, 96));
    const int inner = std::max(0, width - 3 * gap);
    const bool row = inner >= 3 * minButtonWidth + 2 * gap;
    const int rows = row ? 1 : 3;
    const int footerBottom = height - gap - 2 * line;
    const int buttonHeight = std::min(row ? line * 7 / 2 : line * 2,
                                      std::max(0, (footerBottom - top - rows * gap) / rows));
    const int footerTop = footerBottom - rows * buttonHeight - (rows - 1) * gap;
    for (int id : {IDC_WELCOME_TEXT, IDC_WELCOME_LOGIN}) {
        const wchar_t* message = nullptr;
        const int length = LoadStringW(plugin.hDllInstance, id, reinterpret_cast<wchar_t*>(&message), 0);
        if (!length) continue;
        const auto wrapped = wrapParagraph(dc, {message, static_cast<size_t>(length)}, 60 * std::max(1L, metrics.tmAveCharWidth), available);
        if (dialogText(hwnd, id) != wrapped) SetDlgItemTextW(hwnd, id, wrapped.c_str());
        const int textHeight = line * (1 + static_cast<int>(std::count(wrapped.begin(), wrapped.end(), L'\n')));
        const int room = std::max(0, footerTop - gap - y);
        SetWindowPos(GetDlgItem(hwnd, id), nullptr, inset, y, available, std::min(textHeight, room),
                     SWP_NOZORDER | SWP_NOACTIVATE);
        y += textHeight + line;
    }
    SelectObject(dc, previous);
    ReleaseDC(label, dc);
    for (int i = 0; i < 3; ++i) {
        const int share = std::max(0, inner - 2 * gap);
        const int x = gap + (row ? i * gap + i * share / 3 : 0);
        const int w = row ? (i + 1) * share / 3 - i * share / 3 : inner;
        const int buttonY = footerTop + (row ? 0 : i * (buttonHeight + gap));
        SetWindowPos(GetDlgItem(hwnd, buttons[i]), nullptr, x, buttonY, w, buttonHeight,
                     SWP_NOZORDER | SWP_NOACTIVATE |
                     (w >= minButtonWidth && buttonHeight >= line + margin ? SWP_SHOWWINDOW : SWP_HIDEWINDOW));
    }
}

void View::layout(int width, int height) {
    finishDividerDrag();
    if (servers.empty()) return;
    if (narrowAlbums != useNarrowAlbums(width) || coverPixels() != tileSize) {
        changePresentation();
        return;
    }
    sizeReportRows();
    const int dpi = windowDpi(hwnd);
    const int gap = std::max(1, MulDiv(3, dpi, 96));
    HDC dc = GetDC(hwnd);
    auto previous = SelectObject(dc, reinterpret_cast<HFONT>(SendMessageW(list, WM_GETFONT, 0, 0)));
    TEXTMETRICW metrics{};
    GetTextMetricsW(dc, &metrics);
    const int row = std::max(MulDiv(touch ? 48 : 20, dpi, 96), int(metrics.tmHeight) + gap * 2);
    auto controlWidth = [&](int id, int padding) {
        wchar_t label[48]{};
        GetDlgItemTextW(hwnd, id, label, 48);
        RECT extent{};
        const HWND control = GetDlgItem(hwnd, id);
        auto font = reinterpret_cast<HFONT>(SendMessageW(control, WM_GETFONT, 0, 0));
        auto saved = font ? SelectObject(dc, font) : nullptr;
        DrawTextW(dc, label, -1, &extent, DT_CALCRECT | DT_SINGLELINE);
        if (saved) SelectObject(dc, saved);
        int measured = int(extent.right) + MulDiv(padding, dpi, 96);
        if (id != IDC_SEARCH_LABEL && hostLibrary.nativeControls()) {
            const DWORD ideal = MLSkinnedButton_GetIdealSize(control, nullptr);
            measured = std::max(measured, int(LOWORD(ideal)));
        }
        return measured;
    };
    auto move = [&](int id, int x, int y, int w, int h) {
        const bool fits = w > 0 && h > 0 && x >= 0 && x + w <= width && y >= 0 && y + h <= height;
        SetWindowPos(GetDlgItem(hwnd, id), nullptr, x, y, std::max(0, w), std::max(0, h),
                     SWP_NOACTIVATE | SWP_NOZORDER | (fits ? SWP_SHOWWINDOW : SWP_HIDEWINDOW));
    };
    auto visible = [&](int id, bool show) { ShowWindow(GetDlgItem(hwnd, id), show ? SW_SHOWNA : SW_HIDE); };
    int left = gap;
    auto place = [&](int id, int top, int padding) {
        const int w = controlWidth(id, padding);
        move(id, left, top, w, row);
        left += w + gap;
    };
    EnableWindow(GetDlgItem(hwnd, IDC_BACK), !history.empty() || hostLibrary.canGoBack());
    if (!touch || IsWindowEnabled(GetDlgItem(hwnd, IDC_BACK))) place(IDC_BACK, gap, 24);
    else visible(IDC_BACK, false);
    if (!touch) left += 3 * gap;
    place(IDC_SEARCH_LABEL, gap, 0);
    const HWND sortButton = GetDlgItem(hwnd, IDC_SORT_MENU);
    auto buttonFont = reinterpret_cast<HFONT>(SendMessageW(sortButton, WM_GETFONT, 0, 0));
    auto oldFont = buttonFont ? SelectObject(dc, buttonFont) : nullptr;
    int menuWidth = 0;
    // WACUP's skinned button reports the ideal size of its current caption.
    // Measure the whole set in the button font so the toolbar stays still.
    for (const auto& choice : sortChoices(sourceKind())) {
        RECT text{};
        DrawTextW(dc, choice.label.c_str(), -1, &text, DT_CALCRECT | DT_SINGLELINE | DT_NOPREFIX);
        menuWidth = std::max(menuWidth, static_cast<int>(text.right));
    }
    for (const auto& field : viewFields(sourceKind(), customTags)) {
        if (!customTagField(field.key)) continue;
        SIZE extent{};
        GetTextExtentPoint32W(dc, field.label.c_str(), static_cast<int>(field.label.size()), &extent);
        menuWidth = std::max(menuWidth, std::min(static_cast<int>(extent.cx), MulDiv(180, dpi, 96)));
    }
    if (oldFont) SelectObject(dc, oldFont);
    menuWidth += MulDiv(24, dpi, 96);
    int sourceLabelWidth = 0;
    const auto sourceFont = reinterpret_cast<HFONT>(SendDlgItemMessageW(hwnd, IDC_SOURCE_MENU, WM_GETFONT, 0, 0));
    const auto priorFont = sourceFont ? SelectObject(dc, sourceFont) : nullptr;
    auto measureSource = [&](const std::wstring& label) {
        SIZE extent{};
        GetTextExtentPoint32W(dc, label.c_str(), static_cast<int>(label.size()), &extent);
        sourceLabelWidth = std::max(sourceLabelWidth, static_cast<int>(extent.cx));
    };
    measureSource(L"<Selected>");
    for (const auto& scope : searchScopes(servers, !radio())) measureSource(wide(scope.label));
    if (priorFont) SelectObject(dc, priorFont);
    const int available = std::max(0, width - gap * 2);
    const int padding = MulDiv(24, dpi, 96);
    const int sourceWidth = std::min(sourceLabelWidth + padding, std::max(width / 3, row * 4));
    const int menusWidth = sourceWidth + menuWidth + row + gap * 2;
    const int sourceLeft = width - gap - menusWidth;
    const bool wrapMenus = sourceLeft < left + row * 2 + gap;
    int menuTop = wrapMenus ? row + gap * 2 : gap;
    move(IDC_QUERY, left, gap, (wrapMenus ? width : sourceLeft) - gap - left, row);

    int menuX = std::max(gap, sourceLeft);
    auto placeMenu = [&](int id, int desiredWidth) {
        const int w = std::min(desiredWidth, available);
        if (menuX > gap && menuX + w > width - gap) {
            menuX = gap;
            menuTop += row + gap;
        }
        if (w < row || !GetWindowTextLengthW(GetDlgItem(hwnd, id))) {
            visible(id, false);
            return;
        }
        move(id, menuX, menuTop, w, row);
        menuX += w + gap;
    };
    int sourceButtonWidth = sourceWidth, sortButtonWidth = menuWidth;
    if (touch && wrapMenus) {
        const int space = std::max(0, available - row - 2 * gap);
        sourceButtonWidth = std::clamp(space - menuWidth, space / 2, std::max(space / 2, space - row));
        sortButtonWidth = space - sourceButtonWidth;
        menuX = gap;
    }
    placeMenu(IDC_SOURCE_MENU, sourceButtonWidth);
    placeMenu(IDC_SORT_MENU, sortButtonWidth);
    placeMenu(IDC_VIEW_OPTIONS, row);
    const int listTop = menuTop + row + gap;
    int footer = 0;
    if (touch) {
        const int statusHeight = metrics.tmHeight + 2 * gap;
        footer = std::max(listTop, height - row - statusHeight - gap * 3);
        move(IDC_STATUS, gap, footer, available, statusHeight);
        const int actionY = footer + statusHeight + gap;
        const int half = std::max(0, (available - gap) / 2);
        move(IDC_PLAY, gap, actionY, half, row);
        move(IDC_ENQUEUE, gap * 2 + half, actionY, available - gap - half, row);
        visible(IDC_OPEN, false);
        visible(IDC_CACHE_MENU, false);
    } else {
        struct FooterButton { int id, x, line, width; };
        std::vector<FooterButton> footerButtons;
        int footerX = gap, footerLine = 0;
        for (int id : {IDC_PLAY, IDC_ENQUEUE, IDC_OPEN, IDC_CACHE_MENU}) {
            const int w = controlWidth(id, 10);
            if (!currentServer || (id == IDC_OPEN && (showTracks() || radio())) ||
                (id == IDC_CACHE_MENU && radio()) || w > available) {
                visible(id, false);
                continue;
            }
            if (footerX > gap && footerX + w > width - gap) {
                footerX = gap;
                ++footerLine;
            }
            footerButtons.push_back({id, footerX, footerLine, w});
            footerX += w + gap;
        }
        if (footerX > gap && width - gap - footerX < row * 3) {
            footerX = gap;
            ++footerLine;
        }
        footer = std::max(listTop, height - (footerLine + 1) * (row + gap));
        for (const auto& button : footerButtons)
            move(button.id, button.x, footer + button.line * (row + gap), button.width, row);
        move(IDC_STATUS, footerX, footer + footerLine * (row + gap), width - gap - footerX, row);
    }

    paneBounds = {gap, listTop, std::max(gap, width - gap), std::max(listTop, footer - gap)};
    paneGap = gap;
    const int tileGap = MulDiv(4, dpi, 96);
    const int tileHeight = coverDetails() ? tileSize + (narrowAlbums ? 2 : 1) * tileGap :
        tileSize + tileGap + metrics.tmHeight * (touchAlbums() ? 3 : options.coverTitles ? 2 : 0);
    auto headerHeight = [&](HWND control) {
        RECT bounds{};
        GetWindowRect(ListView_GetHeader(control), &bounds);
        return std::max<int>(metrics.tmHeight + tileGap, bounds.bottom - bounds.top);
    };
    const HWND results = GetDlgItem(hwnd, IDC_RESULTS);
    const auto oneRow = ListView_ApproximateViewRect(results, -1, -1, 1);
    const auto twoRows = ListView_ApproximateViewRect(results, -1, -1, 2);
    const int trackHeight = std::max<int>(touch ? MulDiv(48, dpi, 96) : metrics.tmHeight + 2,
                                          HIWORD(twoRows) - HIWORD(oneRow));
    const int albumSpace = 2 * tileHeight + (narrowAlbums ? 0 : headerHeight(list)) + tileGap;
    const int trackSpace = 12 * trackHeight + headerHeight(results) + MulDiv(touch ? 48 : 22, dpi, 96) + tileGap;
    const int thickness = std::max(4, gap * 2);
    const bool previousPreview = hasPreview();
    automaticPreviewFits = paneBounds.bottom - paneBounds.top >= albumSpace + thickness + trackSpace;
    const bool filters = filtered(), preview = hasPreview(), split = filters || preview;
    const bool right = filters ? options.filtersRight : previewRight();
    if (preview != previousPreview) {
        if (!preview) clearPreview();
        queueSelectionUpdate();
    }
    visible(IDC_DIVIDER_H, split && !right);
    visible(IDC_DIVIDER_V, split && right);
    visible(IDC_RESULTS, preview);
    for (int i = 0; i < 3; ++i)
        visible(IDC_FILTER_FIRST + i, filters && i < static_cast<int>(options.filters.size()));
    const int start = right ? paneBounds.left : paneBounds.top;
    const int length = (right ? paneBounds.right : paneBounds.bottom) - start;
    int middle = start + MulDiv(length, options.splitPercent, 100);
    if (preview && options.automaticAlbumLayout) {
        middle = start + std::clamp(middle - start, albumSpace, length - thickness - trackSpace);
    } else if (preview && showTiles() && !right && options.splitPercent == 45) {
        const int caption = options.coverTitles && !options.coverDetails ? 2 * metrics.tmHeight : 0;
        const int coverRow = tileSize + caption + row + gap * 2;
        if (length >= coverRow + std::max(4, gap * 2) + row * 2) middle = std::max(middle, start + coverRow);
    }
    SelectObject(dc, previous);
    ReleaseDC(hwnd, dc);
    layoutPanes(middle, false);
}

void View::layoutPanes(int dividerPosition, bool dragging) {
    const UINT flags = SWP_NOACTIVATE | SWP_NOZORDER | SWP_SHOWWINDOW |
                       (dragging ? SWP_NOREDRAW | SWP_NOCOPYBITS : 0);
    auto place = [flags](HWND control, const RECT& bounds) {
        SetWindowPos(control, nullptr, bounds.left, bounds.top, std::max(0L, bounds.right - bounds.left),
                     std::max(0L, bounds.bottom - bounds.top), flags);
    };
    const bool filters = filtered(), preview = hasPreview();
    const bool right = filters ? options.filtersRight : previewRight();
    RECT first = paneBounds, second = paneBounds;
    if (filters || preview) {
        RECT divider = paneBounds;
        const int thickness = std::max(4, paneGap * 2);
        if (right) {
            first.right = divider.left = dividerPosition;
            second.left = divider.right = dividerPosition + thickness;
        } else {
            first.bottom = divider.top = dividerPosition;
            second.top = divider.bottom = dividerPosition + thickness;
        }
        place(GetDlgItem(hwnd, right ? IDC_DIVIDER_V : IDC_DIVIDER_H), divider);
    }
    const auto previousAlbumPane = albumCaptionPane;
    albumCaptionPane = -1;
    std::array<bool, 5> showPicker{};
    auto report = [&](int pane, HWND control, RECT bounds, const std::wstring& caption) {
        const int edge = MulDiv(touch ? 48 : 22, windowDpi(hwnd), 96);
        if (bounds.bottom - bounds.top > edge && bounds.right - bounds.left >= edge) {
            auto label = GetDlgItem(hwnd, IDC_COLUMN_CAPTION + pane);
            const bool albumCaption = pane == 1 || (pane == 0 && location.kind == BrowseKind::albumTracks);
            if (albumCaption) {
                albumCaptionPane = pane;
                albumTableBounds = bounds;
                SetWindowSubclass(label, albumCaptionProc, 1, reinterpret_cast<DWORD_PTR>(control));
            } else {
                RemoveWindowSubclass(label, albumCaptionProc, 1);
            }
            if (dialogText(hwnd, IDC_COLUMN_CAPTION + pane) != caption) SetWindowTextW(label, caption.c_str());
            if (albumCaption) {
                // Fit the columns at the new width before deciding where the caption belongs.
                RECT current{};
                GetWindowRect(control, &current);
                MapWindowPoints(nullptr, hwnd, reinterpret_cast<POINT*>(&current), 2);
                if (current.left != bounds.left || current.right != bounds.right || current.bottom != bounds.bottom ||
                    current.top < bounds.top || current.top > bounds.top + edge) place(control, bounds);
                showPicker[pane] = true;
                return;
            }
            place(label, {bounds.left, bounds.top, bounds.right - edge, bounds.top + edge});
            place(GetDlgItem(hwnd, IDC_CHOOSE_COLUMNS + pane),
                  {bounds.right - edge, bounds.top, bounds.right, bounds.top + edge});
            bounds.top += edge;
            showPicker[pane] = true;
        }
        place(control, bounds);
    };
    if (showTiles())
        place(list, filters ? second : first);
    else {
        const auto caption =
            showTracks() && location.kind != BrowseKind::albumTracks && location.kind != BrowseKind::playlistTracks
                ? L"Tracks"
                : wide(location.title);
        report(0, list, filters ? second : first, caption);
    }
    if (preview) {
        std::wstring title = L"Tracks";
        const int index = ListView_GetNextItem(list, -1, LVNI_SELECTED);
        if (index >= 0 && index < rowCount() && ListView_GetSelectedCount(list) == 1)
            title = wide(itemAt(index).target.title);
        report(1, GetDlgItem(hwnd, IDC_RESULTS), second, title);
    }
    if (filters) {
        const int n = std::min(3, static_cast<int>(options.filters.size()));
        for (int i = 0; i < n; ++i) {
            RECT pane = first;
            if (right) {
                pane.top += MulDiv(first.bottom - first.top, i, n);
                pane.bottom = first.top + MulDiv(first.bottom - first.top, i + 1, n) - (i + 1 < n ? paneGap : 0);
            } else {
                pane.left += MulDiv(first.right - first.left, i, n);
                pane.right = first.left + MulDiv(first.right - first.left, i + 1, n) - (i + 1 < n ? paneGap : 0);
            }
            const auto fields = filterFields(location.kind, customTags);
            report(2 + i, GetDlgItem(hwnd, IDC_FILTER_FIRST + i), pane, findColumn(fields, options.filters[i])->label);
        }
    }

    for (int i = 0; i < 5; ++i)
        if (!showPicker[i]) {
            ShowWindow(GetDlgItem(hwnd, IDC_CHOOSE_COLUMNS + i), SW_HIDE);
            ShowWindow(GetDlgItem(hwnd, IDC_COLUMN_CAPTION + i), SW_HIDE);
        }
    if (previousAlbumPane >= 0 && albumCaptionPane != previousAlbumPane) {
        HWND oldTable = GetDlgItem(hwnd, previousAlbumPane ? IDC_RESULTS : IDC_TRACKS);
        if (RemoveWindowSubclass(ListView_GetHeader(oldTable), touchAlbumHeaderProc, 1))
            SetWindowPos(oldTable, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
    }
    resizeColumns();
    if (dragging) panePreview.present(hwnd, paneBounds);
    scheduleArtwork();
}

ReportContext View::reportContext(int pane) const {
    ReportContext context{};
    context.serverHasDiscNumbers = serverHasDiscNumbers;
    context.kind = groupedAlbums() ? BrowseKind::albums : sourceKind();
    if (pane >= 2) context.summaryField = options.filters[pane - 2];
    else {
        if (pane == 1) {
            const bool mixed = location.kind == BrowseKind::playlists || location.kind == BrowseKind::favorites;
            context.kind = mixed ? BrowseKind::tracks : BrowseKind::albumTracks;
        }
        if (pane == 0 && filtered()) context.groupFields = options.filters;
        if (location.kind == BrowseKind::artistAlbums) context.artist = wide(location.title);
        if (location.kind == BrowseKind::genreAlbums) context.genre = wide(location.title);
        context.sortField = pane == 1 ? previewSort().key : order.key;
    }
    return context;
}

std::string View::reportKey(int pane) const {
    if (pane >= 2) return "filter." + options.filters.at(pane - 2);
    return pane == 1 || showTracks() ? "tracks" : "items";
}
std::vector<std::string>& View::configuredColumns(int pane) {
    if (pane >= 2) return options.filterColumns.at(options.filters.at(pane - 2));
    return pane == 1 || showTracks() ? options.trackColumns : options.itemColumns;
}
Columns View::reportFields(int pane) const {
    if (pane >= 2) {
        const auto fields = filterFields(location.kind, customTags);
        return summaryFields(findColumn(fields, options.filters.at(pane - 2))->label);
    }
    return viewFields(pane == 1 ? BrowseKind::tracks : groupedAlbums() ? BrowseKind::albums : sourceKind(), customTags);
}
bool View::headerMenu(HWND target, POINT point) {
    for (int i = 0; i < 5; ++i) {
        HWND button = GetDlgItem(hwnd, IDC_CHOOSE_COLUMNS + i);
        if (!IsWindowVisible(button)) continue;
        HWND control = i == 0 ? list : GetDlgItem(hwnd, i == 1 ? IDC_RESULTS : IDC_FILTER_FIRST + i - 2);
        HWND header = ListView_GetHeader(control);
        RECT rect{};
        GetWindowRect(header, &rect);
        if (target != header && (target != control || !PtInRect(&rect, point))) continue;
        if (point.x == -1 && point.y == -1) point = {rect.right, rect.bottom};
        chooseColumns(i, point);
        return true;
    }
    return false;
}

HBITMAP automaticColumnCheck(HWND window) {
    const auto dpi = windowDpi(window);
    const int width = systemMetricForDpi(SM_CXMENUCHECK, dpi), height = systemMetricForDpi(SM_CYMENUCHECK, dpi);
    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth = width;
    info.bmiHeader.biHeight = -height;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    void* bits = nullptr;
    auto bitmap = CreateDIBSection(nullptr, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!bitmap) return nullptr;
    auto dc = CreateCompatibleDC(nullptr);
    const auto prior = SelectObject(dc, bitmap);
    RECT bounds{0, 0, width, height};
    DrawFrameControl(dc, &bounds, DFC_MENU, DFCS_MENUCHECK);
    GdiFlush();
    auto pixels = static_cast<DWORD*>(bits);
    for (int i = 0; i < width * height; ++i)
        pixels[i] = (pixels[i] & 0xffffff) == 0 ? 0xff909090 : 0;
    SelectObject(dc, prior);
    DeleteDC(dc);
    return bitmap;
}

thread_local HMENU columnMenuBeingDrawn = nullptr;

// WACUP paints its own checkmark even when the menu item supplies a bitmap.
// Dim its finished glyph so the skin retains its shape and selection colors.
LRESULT CALLBACK muteAutomaticCheck(int code, WPARAM w, LPARAM l) {
    if (code == HC_ACTION) {
        const auto& message = *reinterpret_cast<const CWPRETSTRUCT*>(l);
        if (message.message == WM_DRAWITEM) {
            const auto& item = *reinterpret_cast<const DRAWITEMSTRUCT*>(message.lParam);
            MENUITEMINFOW field{};
            field.cbSize = sizeof(field);
            field.fMask = MIIM_CHECKMARKS;
            if (item.CtlType == ODT_MENU && reinterpret_cast<HMENU>(item.hwndItem) == columnMenuBeingDrawn &&
                !(item.itemState & ODS_DISABLED) && GetMenuItemInfoW(columnMenuBeingDrawn, item.itemID, FALSE, &field) &&
                field.hbmpChecked) {
                const auto& row = item.rcItem;
                const int height = row.bottom - row.top;
                const COLORREF background = GetPixel(item.hDC, row.left + 3, row.top + height / 2);
                if (background != CLR_INVALID) {
                    const auto source = CreateCompatibleDC(item.hDC);
                    const auto pixel = CreateCompatibleBitmap(item.hDC, 1, 1);
                    const auto prior = SelectObject(source, pixel);
                    SetPixelV(source, 0, 0, background);
                    GdiAlphaBlend(item.hDC, row.left + height / 4, row.top + height / 5,
                        height, height - 2 * (height / 5), source, 0, 0, 1, 1, {AC_SRC_OVER, 0, 115, 0});
                    SelectObject(source, prior);
                    DeleteObject(pixel);
                    DeleteDC(source);
                }
            }
        }
    }
    return CallNextHookEx(nullptr, code, w, l);
}

void View::chooseColumns(int pane, POINT point) {
    if (!IsWindowVisible(GetDlgItem(hwnd, IDC_CHOOSE_COLUMNS + pane))) return;
    HMENU menu = CreatePopupMenu();
    if (!menu) return;
    auto& policy = options.columnPolicies[reportKey(pane)];
    const auto fields = reportFields(pane);
    auto& stored = configuredColumns(pane);
    const auto visible = reports[pane].visibleSettings();
    AppendMenuW(menu, MF_STRING | (policy.automatic ? MF_CHECKED : 0), 1, L"Automatically show and hide columns");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    const auto autoCheck = policy.automatic ? automaticColumnCheck(hwnd) : nullptr;
    for (size_t i = 0; i < fields.size(); ++i) {
        const bool on = std::find(visible.begin(), visible.end(), fields[i].key) != visible.end();
        const bool last = on && (visible.size() == 1 || (policy.automatic && i == 0));
        AppendMenuW(menu, MF_STRING | (on ? MF_CHECKED : 0) | (last ? MF_GRAYED : 0), 2 + i, literalCaption(fields[i].label).c_str());
        if (autoCheck && on && std::find(policy.pinned.begin(), policy.pinned.end(), fields[i].key) == policy.pinned.end())
            SetMenuItemBitmaps(menu, 2 + i, MF_BYCOMMAND, nullptr, autoCheck);
    }
    MLSKINNEDPOPUP popup{};
    popup.cbSize = sizeof(popup);
    popup.hmenu = menu;
    popup.hwnd = hwnd;
    popup.fuFlags = TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON | TPM_RIGHTALIGN;
    popup.x = point.x;
    popup.y = point.y;
    popup.skinStyle = SMS_USESKINFONT;
    const auto previousMenu = columnMenuBeingDrawn;
    columnMenuBeingDrawn = menu;
    const auto paintHook = autoCheck && hostLibrary.nativeControls() ?
        SetWindowsHookExW(WH_CALLWNDPROCRET, muteAutomaticCheck, nullptr, GetCurrentThreadId()) : nullptr;
    const UINT chosen = hostLibrary.popup(popup);
    if (paintHook) UnhookWindowsHookEx(paintHook);
    columnMenuBeingDrawn = previousMenu;
    DestroyMenu(menu);
    if (autoCheck) DeleteObject(autoCheck);
    if (!chosen || chosen > fields.size() + 1) return;
    if (chosen == 1) {
        if (policy.automatic) stored = visible;
        if (!policy.automatic || visible != reports[pane].visible) reports[pane].rowsChanged();
        policy.automatic = !policy.automatic;
    } else {
        const std::string key = fields[chosen - 2].key;
        const bool on = std::find(visible.begin(), visible.end(), key) != visible.end();
        auto remove = [&](auto& keys) { keys.erase(std::remove(keys.begin(), keys.end(), key), keys.end()); };
        remove(policy.hidden);
        remove(policy.pinned);
        (on ? policy.hidden : policy.pinned).push_back(key);
        if (!policy.automatic) {
            remove(stored);
            if (!on) stored.push_back(key);
        }
    }
    saveOptions();
    resizeColumns();
}

void View::setColumns() {
    if (showTiles()) {
        // The same native control presents both tiles and report columns.
        reports[0].visible.clear();
        const auto keys = coverDetails() ? displayColumns() : std::vector<std::string>{"name"};
        setListHeader(list, viewFields(groupedAlbums() ? BrowseKind::albums : sourceKind(), customTags), keys);
        const auto sorted = std::find(keys.begin(), keys.end(), order.key);
        MLSkinnedListView_DisplaySort(list, sorted == keys.end() ? -1 : static_cast<int>(sorted - keys.begin()),
                                      !descending);
    }
    resizeColumns();
}

void View::positionAlbumHeader(HWND changedHeader) {
    if (albumCaptionPane < 0) return;
    HWND table = albumCaptionPane ? GetDlgItem(hwnd, IDC_RESULTS) : list;
    HWND header = ListView_GetHeader(table);
    if (changedHeader && header != changedHeader) return;
    HWND label = GetDlgItem(hwnd, IDC_COLUMN_CAPTION + albumCaptionPane);
    HWND button = GetDlgItem(hwnd, IDC_CHOOSE_COLUMNS + albumCaptionPane);
    const int dpi = windowDpi(table);
    const int gap = MulDiv(4, dpi, 96);
    const RECT bounds = albumTableBounds;
    RECT heading{};
    GetWindowRect(header, &heading);
    int height = heading.bottom - heading.top;
    RECT client{};
    GetClientRect(table, &client);
    int fieldsWidth = 0;
    const int count = Header_GetItemCount(header);
    for (int i = 0; i < count; ++i) fieldsWidth += ListView_GetColumnWidth(table, i);
    const auto title = dialogText(hwnd, GetDlgCtrlID(label));
    const int titleWidth = ListView_GetStringWidth(table, title.c_str());
    const int edge = MulDiv(touch ? 48 : 22, dpi, 96);
    const bool wantTouchHeight = touch && count > 0 && fieldsWidth + gap * 2 + titleWidth + edge <= client.right;
    DWORD_PTR currentMinimum = 0;
    GetWindowSubclass(header, touchAlbumHeaderProc, 1, &currentMinimum);
    if (currentMinimum != static_cast<DWORD_PTR>(wantTouchHeight ? edge : 0)) {
        if (wantTouchHeight) SetWindowSubclass(header, touchAlbumHeaderProc, 1, edge);
        else RemoveWindowSubclass(header, touchAlbumHeaderProc, 1);
        SetWindowPos(table, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
        GetWindowRect(header, &heading);
        height = heading.bottom - heading.top;
    }
    const bool inlineCaption = count > 0 && height >= (touch ? edge : MulDiv(16, dpi, 96)) &&
        fieldsWidth + gap * 2 + titleWidth + height <= client.right;
    auto place = [&](HWND child, RECT rect, bool overlay) {
        RECT current{};
        GetWindowRect(child, &current);
        MapWindowPoints(nullptr, hwnd, reinterpret_cast<POINT*>(&current), 2);
        if (EqualRect(&current, &rect) && (GetWindowLongPtrW(child, GWL_STYLE) & WS_VISIBLE)) return;
        SetWindowPos(child, HWND_TOP, rect.left, rect.top, rect.right - rect.left, rect.bottom - rect.top,
                     SWP_NOACTIVATE | SWP_SHOWWINDOW | (overlay ? 0 : SWP_NOZORDER));
    };
    RECT tableRect = bounds;
    if (!inlineCaption) tableRect.top += edge;
    place(table, tableRect, false);
    int right = bounds.right, top = bounds.top, size = edge;
    if (inlineCaption) {
        GetClientRect(table, &client);
        MapWindowPoints(table, hwnd, reinterpret_cast<POINT*>(&client), 2);
        GetWindowRect(header, &heading);
        MapWindowPoints(nullptr, hwnd, reinterpret_cast<POINT*>(&heading), 2);
        right = std::min<LONG>(bounds.right, client.right);
        top = heading.top;
        size = height;
    }
    const int left = inlineCaption ? client.left + fieldsWidth : bounds.left;
    place(label, {left, top, std::max<LONG>(left, right - size - gap), top + size}, true);
    place(button, {right - size, top, right, top + size}, true);
}

void View::resizeColumns() {
    if (narrowAlbums && !detailRows) {
        LVTILEVIEWINFO tile{};
        tile.cbSize = sizeof(tile);
        tile.dwMask = LVTVIM_TILESIZE;
        tile.dwFlags = LVTVIF_FIXEDSIZE;
        tile.sizeTile = {std::max(1, listViewportWidth(list) - MulDiv(4, windowDpi(hwnd), 96)),
                         tileSize + MulDiv(8, windowDpi(hwnd), 96)};
        ListView_SetTileViewInfo(list, &tile);
    }
    if (showTiles() && !coverDetails()) ListView_SetColumnWidth(list, 0, listViewportWidth(list));
    else if (showTiles()) {
        const auto fields = viewFields(groupedAlbums() ? BrowseKind::albums : sourceKind(), customTags);
        const auto& keys = displayColumns();
        int totalWeight = 0;
        int remaining = listViewportWidth(list);
        for (const auto& key : keys) {
            const auto* field = findColumn(fields, key);
            totalWeight += field->width;
            remaining -= ListView_GetStringWidth(list, field->label.c_str()) + MulDiv(18, windowDpi(hwnd), 96);
        }
        for (int i = 0; i < static_cast<int>(keys.size()); ++i) {
            const auto* field = findColumn(fields, keys[i]);
            const int heading = ListView_GetStringWidth(list, field->label.c_str()) + MulDiv(18, windowDpi(hwnd), 96);
            const int width = heading + MulDiv(std::max(0, remaining), field->width, totalWeight);
            if (width != ListView_GetColumnWidth(list, i)) ListView_SetColumnWidth(list, i, width);
        }
    }
    for (int pane = 0; pane < 5; ++pane) {
        if ((pane == 0 && showTiles()) || (pane == 1 && !hasPreview()) ||
            (pane >= 2 && (!filtered() || pane-2 >= static_cast<int>(options.filters.size())))) continue;
        HWND control = pane == 0 ? list : GetDlgItem(hwnd,pane == 1 ? IDC_RESULTS : IDC_FILTER_FIRST+pane-2);
        const int count = pane == 0 ? rowCount() : pane == 1 ? previewCount() : static_cast<int>(projection.groups[pane-2].size());
        const bool songs = pane == 1 || showTracks();
        auto cell = [&](int index, std::string_view key) {
            if (pane >= 2) return summaryCell(projection.groups[pane-2][index],key);
            if (songs) return formatCell(key,trackValue(pane == 1 ? previewAt(index) : trackAt(index),key));
            return formatCell(key,browseField(itemAt(index),key));
        };
        const auto sort = pane == 1 ? previewSort() : order;
        const auto context = reportContext(pane);
        auto& report = reports[pane];
        ReportColumns::TrackAt songAt;
        if (pane < 2 && songs) songAt = [&](int row) -> const Track& { return pane == 1 ? previewAt(row) : trackAt(row); };
        report.fit(control,reportFields(pane),configuredColumns(pane),options.columnPolicies[reportKey(pane)],
            count,context,cell,songAt);
        if (pane < 2) {
            const auto& keys = report.visible;
            const auto it = std::find(keys.begin(),keys.end(),sort.key);
            MLSkinnedListView_DisplaySort(control,it == keys.end() ? -1 : static_cast<int>(it-keys.begin()),
                                         !(pane == 1 ? sort.descending : descending));
        }
    }
    positionAlbumHeader();
}

LRESULT CALLBACK searchProc(HWND hwnd, UINT msg, WPARAM w, LPARAM l, UINT_PTR, DWORD_PTR view) {
    if (msg == WM_CAPTURECHANGED) {
        const int id = GetDlgCtrlID(hwnd);
        if (id == IDC_DIVIDER_H || id == IDC_DIVIDER_V)
            SendMessageW(reinterpret_cast<HWND>(view), dividerReleased, 0, 0);
    }
    if (msg == WM_GETDLGCODE || msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN || msg == WM_CHAR) {
        const int id = GetDlgCtrlID(hwnd);
        const HWND browser = reinterpret_cast<HWND>(view);
        const bool control = GetKeyState(VK_CONTROL) < 0;
        const bool alt = GetKeyState(VK_MENU) < 0;
        const bool shift = GetKeyState(VK_SHIFT) < 0;
        const bool list = id == IDC_TRACKS || id == IDC_DETAIL_TILES || id == IDC_RESULTS ||
            (id >= IDC_FILTER_FIRST && id <= IDC_FILTER_THIRD);
        if (msg == WM_CHAR) {
            if (w == 6 && control && !shift && !alt) return 0; // Ctrl+F
            if (list && w == 1) return 0;
            return DefSubclassProc(hwnd, msg, w, l);
        }
        if (control && !shift && !alt && w == 'A' && list) {
            if (msg == WM_GETDLGCODE) return DefSubclassProc(hwnd, msg, w, l) | DLGC_WANTMESSAGE;
            ListView_SetItemState(hwnd, -1, LVIS_SELECTED, LVIS_SELECTED);
            return 0;
        }
        if (control && !shift && !alt && w == 'F') {
            HWND query = GetDlgItem(browser, IDC_QUERY);
            if (IsWindowVisible(query) && IsWindowEnabled(query)) {
                if (msg == WM_GETDLGCODE) return DefSubclassProc(hwnd, msg, w, l) | DLGC_WANTMESSAGE;
                SetFocus(query);
                SendMessageW(query, EM_SETSEL, 0, -1);
                return 0;
            }
        }
        if (alt && !control && !shift && w == VK_LEFT && IsWindowEnabled(GetDlgItem(browser, IDC_BACK))) {
            if (msg == WM_GETDLGCODE) return DefSubclassProc(hwnd, msg, w, l) | DLGC_WANTMESSAGE;
            if (!(l & (1L << 30))) SendMessageW(browser, WM_COMMAND, IDC_BACK, 0);
            return 0;
        }
        const bool welcomeAction = id == IDC_ADD_SERVER || id == IDC_IMPORT_BACKUP || id == IDC_DISABLE_PLUGIN ||
            (id == IDC_BACK && GetDlgItem(browser, IDC_WELCOME_TEXT));
        if (!alt && (w == VK_F2 || w == VK_F5 || (w == VK_RETURN && (id == IDC_QUERY || welcomeAction)))) {
            if (msg == WM_GETDLGCODE) return DefSubclassProc(hwnd, msg, w, l) | DLGC_WANTMESSAGE;
            const int command = w == VK_RETURN && welcomeAction ? id : (w == VK_F2 ? IDC_EDIT_VIEW : IDC_SEARCH);
            SendMessageW(reinterpret_cast<HWND>(view), WM_COMMAND, command, 0);
            return 0;
        }
    }
    return DefSubclassProc(hwnd, msg, w, l);
}

INT_PTR CALLBACK welcomeProc(HWND hwnd, UINT msg, WPARAM w, LPARAM l) {
    try {
        switch (msg) {
        case WM_INITDIALOG: {
            app->activeView = hwnd;
            skinWindow(hwnd, SKINNEDWND_TYPE_DIALOG);
            skinWindow(GetDlgItem(hwnd, IDC_WELCOME_TEXT), SKINNEDWND_TYPE_STATIC);
            skinWindow(GetDlgItem(hwnd, IDC_WELCOME_LOGIN), SKINNEDWND_TYPE_STATIC);
            for (int id : {IDC_BACK, IDC_IMPORT_BACKUP, IDC_ADD_SERVER, IDC_DISABLE_PLUGIN}) {
                const auto button = GetDlgItem(hwnd, id);
                skinWindow(button, SKINNEDWND_TYPE_BUTTON);
                SetWindowSubclass(button, searchProc, 1, reinterpret_cast<DWORD_PTR>(hwnd));
            }
            RECT bounds{};
            GetClientRect(hwnd, &bounds);
            layoutWelcome(hwnd, bounds.right, bounds.bottom);
            EnableWindow(GetDlgItem(hwnd, IDC_BACK), hostLibrary.canGoBack());
            return TRUE;
        }
        case WM_SIZE: layoutWelcome(hwnd, LOWORD(l), HIWORD(l)); return TRUE;
        case profilesChanged:
            EnableWindow(GetDlgItem(hwnd, IDC_BACK), hostLibrary.canGoBack());
            return TRUE;
        case WM_COMMAND:
            if (HIWORD(w) != BN_CLICKED) break;
            if (LOWORD(w) == IDC_IMPORT_BACKUP) {
                if (auto backup = importConnections(hwnd, plugin.hDllInstance, hostLibrary)) configure(hwnd, 0, false, &*backup);
                return TRUE;
            }
            if (LOWORD(w) == IDC_DISABLE_PLUGIN) {
                if (MessageBoxW(hwnd, L"Disable Tangerine Stream? You can enable it again in Preferences under "
                                L"Plug-ins, Media Library.", pluginName,
                                MB_YESNO | MB_DEFBUTTON2 | MB_ICONQUESTION) == IDYES) {
                    setLibraryDisabled(true);
                    const auto treeId = app->treeId;
                    if (hostLibrary.canGoBack()) hostLibrary.goBack();
                    hostLibrary.remove(treeId);
                    quit();
                }
                return TRUE;
            }
            if (LOWORD(w) == IDC_ADD_SERVER) { configure(hwnd, 0, true); return TRUE; }
            if (LOWORD(w) == IDC_BACK) { hostLibrary.goBack(); return TRUE; }
            break;
        case WM_DESTROY:
            if (app) app->forgetView(hwnd);
            break;
        }
    } catch (const std::exception& error) { showError(hwnd, error); }
    return FALSE;
}

INT_PTR CALLBACK viewProc(HWND hwnd, UINT msg, WPARAM w, LPARAM l) {
    auto view = reinterpret_cast<View*>(GetWindowLongPtrW(hwnd, DWLP_USER));
    try {
        if (msg == WM_INITDIALOG && app) {
            view = new View(hwnd, *reinterpret_cast<const Navigation*>(l));
            SetWindowLongPtrW(hwnd, DWLP_USER, reinterpret_cast<LONG_PTR>(view));
            app->activeView = hwnd;
            for (HWND child = GetWindow(hwnd, GW_CHILD); child; child = GetWindow(child, GW_HWNDNEXT))
                SetWindowSubclass(child, searchProc, 1, reinterpret_cast<DWORD_PTR>(hwnd));
            if (!app->sourceQuery.empty()) {
                SetDlgItemTextW(hwnd, IDC_QUERY, app->sourceQuery.c_str());
                app->sourceQuery.clear();
            }
            view->populateServers();
            if (auto range = std::exchange(app->sourceQuerySelection, std::nullopt)) {
                HWND search = GetDlgItem(hwnd, IDC_QUERY);
                SetFocus(search);
                SendMessageW(search, EM_SETSEL, range->first, range->second);
                return FALSE;
            }
            return TRUE;
        }
        if (!view) return FALSE;
        switch (msg) {
        case WM_MOUSEMOVE: case WM_LBUTTONUP:
            if (GetCapture() == hwnd) {
                POINT point{static_cast<short>(LOWORD(l)), static_cast<short>(HIWORD(l))};
                view->drag(point, msg == WM_LBUTTONUP);
            }
            break;
        case WM_CANCELMODE: case WM_CAPTURECHANGED: view->cancelDrag(); break;
        case WM_KEYDOWN: if (w == VK_ESCAPE) view->cancelDrag(); break;
        case inputDevicesChanged: view->refreshInputLayout(); return TRUE;
        case dividerReleased: view->finishDividerDrag(); return TRUE;
        case WM_CONTEXTMENU: {
            const auto control = reinterpret_cast<HWND>(w);
            POINT point{static_cast<short>(LOWORD(l)),static_cast<short>(HIWORD(l))};
            if (view->headerMenu(control, point) || view->trackMenu(control, point)) return TRUE;
            break;
        }
        case WM_SIZE: view->layout(LOWORD(l), HIWORD(l)); return TRUE;
        case 0x02e3: { // WM_DPICHANGED_AFTERPARENT on per-monitor-aware hosts
            RECT bounds{};
            GetClientRect(hwnd, &bounds);
            view->layout(bounds.right, bounds.bottom);
            return TRUE;
        }
        case WM_SHOWWINDOW:
            if (!w) view->finishDividerDrag();
            view->scheduleArtwork(); break;
        case WM_COMMAND: view->command(LOWORD(w), HIWORD(w)); return TRUE;
        case WM_NOTIFY: {
            auto notification = reinterpret_cast<NMHDR*>(l);
            const bool previewList = notification->idFrom == IDC_RESULTS;
            if (notification->code == NM_RCLICK && (previewList || notification->hwndFrom == view->list)) {
                auto point = reinterpret_cast<NMITEMACTIVATE*>(l)->ptAction;
                ClientToScreen(notification->hwndFrom, &point);
                if (view->trackMenu(notification->hwndFrom, point)) {
                    SetWindowLongPtrW(hwnd, DWLP_MSGRESULT, TRUE);
                    return TRUE;
                }
            }
            if (notification->code == NM_CUSTOMDRAW && (previewList || notification->hwndFrom == view->list)) {
                auto& draw = *reinterpret_cast<NMLVCUSTOMDRAW*>(l);
                if (draw.nmcd.dwDrawStage == CDDS_PREPAINT) {
                    SetWindowLongPtrW(hwnd, DWLP_MSGRESULT, CDRF_NOTIFYITEMDRAW);
                    return TRUE;
                }
                const auto row = draw.nmcd.dwItemSpec;
                if (draw.nmcd.dwDrawStage == CDDS_ITEMPREPAINT &&
                    view->missingRow(previewList, row) &&
                    !ListView_GetItemState(notification->hwndFrom, row, LVIS_SELECTED)) {
                    draw.clrText = GetSysColor(COLOR_GRAYTEXT);
                    SetWindowLongPtrW(hwnd, DWLP_MSGRESULT, CDRF_NEWFONT);
                    return TRUE;
                }
            }
            if (notification->idFrom == IDC_RESULTS || (notification->idFrom >= IDC_FILTER_FIRST && notification->idFrom <= IDC_FILTER_THIRD)) {
                if (notification->code == LVN_GETDISPINFOW) { view->displayOther(*reinterpret_cast<NMLVDISPINFOW*>(l)); return TRUE; }
                if (notification->idFrom == IDC_RESULTS) {
                    if (notification->code == LVN_COLUMNCLICK) { view->sortColumn(reinterpret_cast<NMLISTVIEW*>(l)->iSubItem, true); return TRUE; }
                    if (notification->code == NM_SETFOCUS) view->focusResults(true);
                    if (notification->code == LVN_ITEMCHANGED || notification->code == LVN_ODSTATECHANGED) view->queueSelectionUpdate();
                    if (notification->code == NM_DBLCLK || (notification->code == LVN_KEYDOWN &&
                        reinterpret_cast<NMLVKEYDOWN*>(l)->wVKey == VK_RETURN)) view->playPreview();
                } else if (notification->code == LVN_ITEMCHANGED || notification->code == LVN_ODSTATECHANGED) {
                    view->filterEvent(static_cast<int>(notification->idFrom) - IDC_FILTER_FIRST);
                }
                if (notification->code == LVN_BEGINDRAG) { view->beginDrag(*reinterpret_cast<NMLISTVIEW*>(l)); return TRUE; }
                break;
            }
            if (notification->hwndFrom != view->list) break;
            if (notification->code == LVN_COLUMNCLICK) view->sortColumn(reinterpret_cast<NMLISTVIEW*>(l)->iSubItem);
            if (notification->code == NM_SETFOCUS) view->focusResults(false);
            if (notification->code == LVN_ODCACHEHINT || notification->code == LVN_ENDSCROLL)
                view->scheduleArtwork();
            if (notification->code == LVN_BEGINDRAG) {
                view->beginDrag(*reinterpret_cast<NMLISTVIEW*>(l));
                return TRUE;
            }
            if (notification->code == LVN_GETDISPINFOW) {
                view->display(*reinterpret_cast<NMLVDISPINFOW*>(l));
                return TRUE;
            }
            if (notification->code == NM_DBLCLK)
                view->activate(reinterpret_cast<NMITEMACTIVATE*>(l)->iItem);
            if (notification->code == LVN_KEYDOWN) {
                auto key = reinterpret_cast<NMLVKEYDOWN*>(l)->wVKey;
                if (key == VK_ESCAPE) view->cancelDrag();
                if (key == VK_RETURN) view->activate(ListView_GetNextItem(view->list, -1, LVNI_SELECTED));
            }
            if (notification->code == LVN_ODSTATECHANGED) view->queueSelectionUpdate();
            if (notification->code == LVN_ITEMCHANGED) {
                const auto& change = *reinterpret_cast<const NMLISTVIEW*>(l);
                if ((change.uOldState ^ change.uNewState) & LVIS_SELECTED) view->queueSelectionUpdate();
            }
            break;
        }
        case WM_TIMER:
            if (w == playlistMenuTimer) { view->showTrackMenu(); return TRUE; }
            if (w == viewTimer) view->refresh();
            if (w == coverSettleTimer) view->settleCoverScroll();
            if (w == coverRetryTimer) { KillTimer(hwnd, coverRetryTimer); view->updateArtworkViewport(true); }
            if (w == searchTimer) { KillTimer(hwnd, searchTimer); view->searchChanged(); }
            if (w == splitTimer) { KillTimer(hwnd, splitTimer); view->saveOptions(); }
            return TRUE;
        case profilesChanged:
            if (l) view->setCategory(static_cast<BrowseKind>(w));
            view->populateServers();
            return TRUE;
        case viewReady:
            if (auto result = app->takeResult(hwnd)) view->receive(std::move(*result));
            return TRUE;
        case detailsReady:
            if (auto result = app->takeDetails(hwnd)) view->receiveDetails(std::move(*result));
            return TRUE;
        case filtersChanged: view->filterSelectionChanged(static_cast<int>(w)); return TRUE;
        case ArtworkLoader::readyMessage: view->receiveArtwork(); return TRUE;
        case artworkViewportChanged: view->updateArtworkViewport(); return TRUE;
        case populateTiles: view->fillTiles(); return TRUE;
        case albumHeaderChanged: view->positionAlbumHeader(reinterpret_cast<HWND>(w)); return TRUE;
        case selectionChanged: view->updateSelection(); return TRUE;
        case playlistEditFinished: view->setStatus(*reinterpret_cast<const std::string*>(l)); return TRUE;
        case WM_DESTROY:
            if (app && app->activeView == hwnd) {
                app->forgetView(hwnd);
                hostLibrary.highlightRows({});
            }
            SetWindowLongPtrW(hwnd, DWLP_USER, 0);
            delete view;
            return TRUE;
        }
    } catch (const std::exception& error) {
        if (msg == WM_TIMER) SetDlgItemTextW(hwnd, IDC_STATUS, wide(error.what()).c_str());
        else showError(hwnd, error);
    }
    return FALSE;
}

UINT_PTR addTreeItem(std::wstring label, std::wstring invariant, UINT_PTR parent, bool branch, int iconResource = 0) {
    return hostLibrary.insert(std::move(label), std::move(invariant), parent, branch, iconResource);
}

void highlightSources() {
    std::set<UINT_PTR> rows;
    // With one source, the host caret already identifies the clicked root or category.
    if (app->sourceCount() > 1) {
        for (const auto& [row, node] : app->navigation) {
            if (node.server && app->includesServer(node.server) &&
                (app->sourceCategory != BrowseKind::radio || node.library.empty()) &&
                (node.branch || node.category == app->sourceCategory))
                rows.insert(row);
        }
    }
    hostLibrary.highlightRows(rows, app->treeId);
}

void showSourcesAt(UINT_PTR target, BrowseKind category, std::set<Id> servers) {
    if (!target) return;
    app->sourceLibrary = app->navigation.at(target).library;
    app->sourceServers = std::move(servers);
    if (app->sourceServers.size() == 1) app->selectedServer = *app->sourceServers.begin();
    app->sourceCategory = category;
    // The host owns one caret. Carry the category and query across the view it creates for that row.
    if (hostLibrary.selection() != target || !app->activeView) {
        app->sourceTarget = target;
        HWND search = app->activeView ? GetDlgItem(app->activeView, IDC_QUERY) : nullptr;
        app->sourceQuery = search ? dialogText(app->activeView, IDC_QUERY) : std::wstring{};
        app->sourceQuerySelection.reset();
        if (search && GetFocus() == search) {
            auto& range = app->sourceQuerySelection.emplace();
            SendMessageW(search, EM_GETSEL, reinterpret_cast<WPARAM>(&range.first), reinterpret_cast<LPARAM>(&range.second));
        }
        hostLibrary.select(target);
    } else {
        highlightSources();
        SendMessageW(app->activeView, profilesChanged, static_cast<WPARAM>(category), 1);
    }
}

void selectSources(BrowseKind category, std::set<Id> servers, Id preferred, std::string library) {
    if (app->serverBranches.empty()) {
        showSourcesAt(app->treeId, category, std::move(servers));
        return;
    }
    const auto count = servers.empty() ? app->serverBranches.size() : servers.size();
    const auto caret = app->navigation.find(hostLibrary.selection());
    if (!preferred && caret != app->navigation.end()) preferred = caret->second.server;
    UINT_PTR target = 0, fallbackRoot = 0;
    for (const auto& [row, node] : app->navigation) {
        if (!node.server || (!servers.empty() && !servers.count(node.server))) continue;
        if (node.library != library) continue;
        if (count == 1 && node.branch && node.library.empty()) {
            // Music categories may be nested under libraries, but radio is always on the server.
            fallbackRoot = row;
            continue;
        }
        if (node.branch != (count > 1) || (!node.branch && node.category != category)) continue;
        if (!target) target = row;
        if (node.server == preferred) { target = row; break; }
    }
    showSourcesAt(target ? target : fallbackRoot, category, std::move(servers));
}

bool onBranchClick(const NavigationClick& click) {
    if (!app) return false;
    const auto found = app->navigation.find(click.id);
    if (found == app->navigation.end() || !found->second.branch) return false;
    auto& node = found->second;
    try {
        const bool reveal = node.revealOnFirstClick && !click.wasExpanded;
        if (node.revealOnFirstClick && (click.wasExpanded || click.revealSubtree())) {
            app->store.rememberBranchVisit(node.server, node.library);
            node.revealOnFirstClick = false;
        }
        // WACUP also selects the row on an icon click. In a combined view the
        // disclosure only changes which categories can be seen.
        if (click.discloseOnly) {
            if (!node.server && click.wasExpanded && hostLibrary.selection() != click.id)
                showSourcesAt(click.id, app->sourceCategory, app->sourceServers);
            if (!reveal) TreeView_Expand(click.tree, click.item, click.wasExpanded ? TVE_COLLAPSE : TVE_EXPAND);
            return true;
        }
        if (click.toggleSelection && node.server && node.library.empty()) {
            if (!app->activeView) {
                showSourcesAt(click.id, node.category, {node.server});
                return true;
            }
            auto servers = app->sourceServers;
            if (servers.empty())
                for (const auto& branch : app->serverBranches) servers.insert(branch.server);
            if (!servers.count(node.server)) servers.insert(node.server);
            else if (servers.size() > 1) servers.erase(node.server);
            if (servers.size() == app->serverBranches.size()) servers.clear();
            selectSources(app->sourceCategory, std::move(servers), node.server);
            return true;
        }
        // A second click on the caret row produces no host selection notification.
        if (!click.disclosure && app->activeView && hostLibrary.selection() == click.id) {
            std::set<Id> single;
            if (node.server) single.insert(node.server);
            if (single != app->sourceServers || node.library != app->sourceLibrary || node.category != app->sourceCategory)
                showSourcesAt(click.id, node.category, std::move(single));
        }
    } catch (const std::exception& error) { showError(plugin.hwndLibraryParent, error); }
    return false;
}

void refreshNavigation() {
    const auto profiles = app->store.servers();
    const bool needsRoot = profiles.empty() || app->store.sharedRoot();
    auto& existing = app->serverBranches;
    if (!app->navigation.empty() && needsRoot == (app->treeId != 0) &&
        std::equal(profiles.begin(), profiles.end(), existing.begin(), existing.end(),
            [](const Server& profile, const ServerBranch& branch) {
                return profile.id == branch.server && profile.name == branch.name && profile.libraries == branch.libraries;
            })) return;

    const auto current = app->navigation.find(hostLibrary.selection());
    const bool restore = current != app->navigation.end();
    const bool restoreRoot = restore && current->second.branch && (!current->second.server || app->sourceCount() == 1);
    const Id caretServer = restore ? current->second.server : 0;
    const auto category = app->sourceCategory;
    auto library = app->sourceLibrary;
    auto selection = app->sourceServers;
    for (auto it = selection.begin(); it != selection.end();) {
        if (std::none_of(profiles.begin(), profiles.end(), [&](const auto& p) { return p.id == *it; }))
            it = selection.erase(it);
        else ++it;
    }
    if (selection.size() > 1 && selection.size() == profiles.size()) selection.clear();
    if (existing.empty() && profiles.size() == 1) selection.insert(profiles.front().id);
    if (std::none_of(profiles.begin(), profiles.end(), [&](const auto& p) {
        return selection.count(p.id) && p.libraries.size() > 1 && p.libraries.count(library);
    })) library.clear();
    std::vector<UINT_PTR> oldRoots;
    if (app->treeId) oldRoots.push_back(app->treeId);
    else for (const auto& branch : existing) oldRoots.push_back(branch.treeItem);

    // Build the replacement before removing a selected row; the host can create a view during selection.
    std::map<UINT_PTR, Navigation> navigation;
    std::vector<ServerBranch> branches;
    std::vector<UINT_PTR> newRoots;
    UINT_PTR root = 0;
    try {
        newRoots.reserve(needsRoot ? 1 : profiles.size());
        if (needsRoot) {
            root = addTreeItem(pluginName, pluginName, 0, !profiles.empty(), profiles.empty() ? IDB_NAV_WELCOME : 0);
            newRoots.push_back(root);
            navigation.emplace(root, Navigation{BrowseKind::albums, 0, !profiles.empty(), !app->store.hasVisitedBranch(0)});
        }
        for (const auto& profile : profiles) {
            const auto invariant = (root ? L"server-" : L"Tangerine Stream server-") + std::to_wstring(profile.id);
            auto id = addTreeItem(wide(profile.name), invariant, root, true);
            if (!root) newRoots.push_back(id);
            branches.push_back({profile.id, profile.name, id, profile.libraries});
            navigation.emplace(id, Navigation{BrowseKind::albums, profile.id, true, !app->store.hasVisitedBranch(profile.id)});
            const bool multipleLibraries = profile.libraries.size() > 1;
            auto addCategories = [&](UINT_PTR parent, const std::string& libraryId) {
                for (const auto& entry : categories) {
                    // Stations belong to the account, not to a music library.
                    if (entry.kind == BrowseKind::radio ? parent != id : multipleLibraries && parent == id) continue;
                    const auto child = addTreeItem(entry.name, entry.name, parent, false, entry.iconResource);
                    navigation.emplace(child, Navigation{entry.kind, profile.id, false, false, libraryId});
                }
            };
            if (multipleLibraries) for (const auto& [libraryId, name] : profile.libraries) {
                auto branch = addTreeItem(wide(name), L"library-" + wide(libraryId), id, true);
                navigation.emplace(branch, Navigation{BrowseKind::albums, profile.id, true,
                    !app->store.hasVisitedBranch(profile.id, libraryId), libraryId});
                addCategories(branch, libraryId);
            }
            addCategories(id, {});
        }
    } catch (...) {
        for (auto id : newRoots) hostLibrary.remove(id);
        throw;
    }
    app->treeId = root;
    app->navigation.swap(navigation);
    existing.swap(branches);
    app->sourceServers = std::move(selection);
    app->sourceLibrary = library;
    if (restore) {
        UINT_PTR rootToRestore = 0;
        if (restoreRoot) {
            if (!caretServer) rootToRestore = app->treeId;
            for (const auto& branch : existing)
                if (branch.server == caretServer && library.empty()) rootToRestore = branch.treeItem;
            if (!library.empty()) for (const auto& [row,node] : app->navigation)
                if (node.branch && node.server == caretServer && node.library == library) rootToRestore = row;
        }
        if (rootToRestore) showSourcesAt(rootToRestore, category, app->sourceServers);
        else selectSources(category, app->sourceServers, caretServer, library);
    }
    for (auto id : oldRoots) hostLibrary.remove(id);
}

int locateJumpTrack(Id key) {
    auto track = app->store.track(key);
    if (!track.key) throw Error("This track is no longer available.");
    if (track.metadata.missing && !track.bytes) throw Error("This track is missing from the server.");
    if (!app->store.networkAvailable(track.server) && !track.bytes)
        throw Error("This track is unavailable offline.");
    const auto player = plugin.hwndWinampParent;
    const int length = static_cast<int>(SendMessageW(player, WM_WA_IPC, 0, IPC_GETLISTLENGTH));
    for (int i = 0; i < length; ++i) {
        if (app->playback.key(hostPlayer.playlistFile(i)) == key) return i;
    }
    const auto file = app->playlistFile(track);
    const auto title = wide(playlistTitle(track));
    hostPlayer.enqueue(file.c_str(), title.c_str(), track.duration ? track.duration : -1);
    if (SendMessageW(player, WM_WA_IPC, 0, IPC_GETLISTLENGTH) != length + 1 ||
        app->playback.key(hostPlayer.playlistFile(length)) != key)
        throw Error("The player could not add this track to the playlist.");
    return length;
}

void attachLibrary() {
    if (!SetWindowSubclass(plugin.hwndWinampParent, playerProc, playerSubclass, 0))
        throw Error("WACUP playback notifications could not be attached.");
    app->attached = true;
    attachJumpToFile(plugin.hwndLibraryParent, plugin.hwndWinampParent, plugin.hDllInstance,
                     app->store, hostLibrary, locateJumpTrack);
    if (!SetTimer(plugin.hwndWinampParent, playbackTimer, 350, nullptr))
        throw Error("WACUP playback tracking could not start.");
    refreshNavigation();
    std::unique_lock lock(inputMutex);
    inputProfile = app.get();
}

void detachLibrary() {
    detachJumpToFile();
    if (app->attached) {
        KillTimer(plugin.hwndWinampParent, playbackTimer);
        RemoveWindowSubclass(plugin.hwndWinampParent, playerProc, playerSubclass);
    }
    if (app->activeView && IsWindow(app->activeView)) DestroyWindow(app->activeView);
    app.reset();
}

void layoutRecovery(HWND hwnd) {
    RECT pane{};
    GetClientRect(hwnd, &pane);
    RECT units{0, 0, 8, 8};
    MapDialogRect(hwnd, &units);
    const int inset = units.right;
    const HWND label = GetDlgItem(hwnd, IDC_RECOVERY_MESSAGE);
    HDC dc = GetDC(label);
    auto previous = SelectObject(dc, reinterpret_cast<HFONT>(SendMessageW(label, WM_GETFONT, 0, 0)));
    const int width = std::max(1L, pane.right - 2 * inset);
    std::wstring_view remaining = recoveryReason;
    std::wstring message;
    while (!remaining.empty()) {
        const auto end = remaining.find(L"\r\n");
        message += wrapParagraph(dc, remaining.substr(0, end), inset * 33, width);
        if (end == remaining.npos) break;
        message += L"\r\n";
        remaining.remove_prefix(end + 2);
    }
    if (dialogText(hwnd, IDC_RECOVERY_MESSAGE) != message) SetWindowTextW(label, message.c_str());
    RECT text{0, 0, width, 0};
    DrawTextW(dc, message.c_str(), -1, &text, DT_CALCRECT | DT_NOPREFIX);
    MoveWindow(label, inset, units.bottom, width, text.bottom, TRUE);
    const int y = units.bottom + text.bottom + units.bottom;
    const int buttonWidth = std::min(width, inset * 15);
    RECT caption{0, 0, std::max(1, buttonWidth - inset), 0};
    DrawTextW(dc, dialogText(hwnd, IDC_SEPARATE_LIBRARY).c_str(), -1, &caption, DT_CALCRECT | DT_WORDBREAK);
    MoveWindow(GetDlgItem(hwnd, IDC_SEPARATE_LIBRARY), inset, y, buttonWidth, caption.bottom + units.bottom, TRUE);
    SelectObject(dc, previous);
    ReleaseDC(label, dc);
}

INT_PTR CALLBACK recoveryProc(HWND hwnd, UINT msg, WPARAM w, LPARAM) {
    try {
        if (msg == WM_INITDIALOG) {
            recoveryView = hwnd;
            SetDlgItemTextW(hwnd, IDC_RECOVERY_MESSAGE, recoveryReason.c_str());
            skinWindow(hwnd, SKINNEDWND_TYPE_DIALOG);
            skinWindow(GetDlgItem(hwnd, IDC_RECOVERY_MESSAGE), SKINNEDWND_TYPE_STATIC);
            skinWindow(GetDlgItem(hwnd, IDC_SEPARATE_LIBRARY), SKINNEDWND_TYPE_BUTTON);
            layoutRecovery(hwnd);
            return TRUE;
        }
        if (msg == WM_SIZE) layoutRecovery(hwnd);
        if (msg == WM_DESTROY && recoveryView == hwnd) recoveryView = nullptr;
        if (msg != WM_COMMAND || HIWORD(w) != BN_CLICKED) return FALSE;
        if (LOWORD(w) == IDC_SEPARATE_LIBRARY && !app) {
            if (MessageBoxW(hwnd, L"Start a separate library with this version of Tangerine Stream?\n\n"
                            L"Tangerine Stream will try to copy your server settings. If it can't, you'll need to add your servers again. "
                            L"Offline music and pending listens stay in your original library.", pluginName,
                            MB_YESNO | MB_DEFBUTTON2 | MB_ICONQUESTION) != IDYES) return TRUE;
            auto services = hostApiServices(plugin.hwndWinampParent);
            try { app = std::make_unique<App>(separateProfile.parent_path(), services, ServerRecovery::confirmed); }
            catch (const IncompatibleLibrary&) { app = std::make_unique<App>(separateProfile, services); }
            try { attachLibrary(); }
            catch (...) {
                detachLibrary();
                throw;
            }
            const auto previous = std::exchange(recoveryRoot, 0);
            selectSources(BrowseKind::albums, {});
            hostLibrary.remove(previous);
            return TRUE;
        }
    } catch (const std::exception& error) { showError(hwnd, error); }
    return FALSE;
}

int init() {
    try {
        libraryDisabled = GetPrivateProfileIntW(L"Plugins", L"ml_tangerinestream.dll", 0, pluginProfile().c_str()) != 0;
        if (libraryDisabled) return 0; // Older hosts can still enable it through Configure.
        closingInput = false;
        hostPlayer.attach(plugin.hwndWinampParent);
        hostLibrary.attach(plugin.hwndLibraryParent, plugin.hwndWinampParent, hostPlayer.unicode(), plugin.hDllInstance, onBranchClick);
        INITCOMMONCONTROLSEX controls{sizeof(controls), ICC_LISTVIEW_CLASSES | ICC_BAR_CLASSES | ICC_TAB_CLASSES};
        if (!InitCommonControlsEx(&controls)) throw Error("Windows could not initialize Media Library controls.");
        const auto settings = settingsDirectory(plugin.hwndWinampParent);
        if (settings.empty()) throw Error("The player did not provide its profile directory.");
        auto profile = settings / L"Plugins" / pluginName;
        for (;;) {
            try {
                app = std::make_unique<App>(profile, hostApiServices(plugin.hwndWinampParent));
                break;
            } catch (const IncompatibleLibrary& reason) {
                profile /= Store::separateLibraryDirectory;
                if (!std::filesystem::exists(profile / L"library.sqlite3")) {
                    separateProfile = profile;
                    recoveryReason = wide(reason.what());
                    break;
                }
            }
        }
        if (app) attachLibrary();
        else recoveryRoot = addTreeItem(pluginName, pluginName, 0, false, IDB_NAV_WELCOME);
        setDefaultPluginDescription(settings, L"library", L"ml_tangerinestream.dll",
                                    L"Navidrome and OpenSubsonic browsing by COOLTRAINER");
        return 0;
    } catch (const std::exception& error) {
        // Roll back a failed registration. At normal shutdown WACUP saves the tree order itself.
        if (app && app->treeId) {
            hostLibrary.remove(app->treeId);
        } else if (app) {
            for (const auto& branch : app->serverBranches) hostLibrary.remove(branch.treeItem);
        }
        if (recoveryRoot) hostLibrary.remove(recoveryRoot);
        quit();
        showError(plugin.hwndLibraryParent, error);
        return 1;
    }
}

void quit() {
    exportMenu.remove();
    closingInput = true;
    { std::unique_lock lock(inputMutex); inputProfile = nullptr; }
    if (recoveryView) DestroyWindow(recoveryView);
    recoveryRoot = 0;
    separateProfile.clear();
    recoveryReason.clear();
    hostLibrary.detach();
    if (app) detachLibrary();
}

INT_PTR message(int type, INT_PTR a, INT_PTR b, INT_PTR c) {
    try {
        if (!app) {
            if (libraryDisabled && type == ML_MSG_CONFIG) {
                if (MessageBoxW(reinterpret_cast<HWND>(a), L"Enable Tangerine Stream in the Media Library?",
                                pluginName, MB_YESNO | MB_ICONQUESTION) == IDYES) {
                    setLibraryDisabled(false);
                    init();
                }
                return TRUE;
            }
            if (recoveryRoot && type == ML_MSG_TREE_ONCREATEVIEW && static_cast<UINT_PTR>(a) == recoveryRoot)
                return reinterpret_cast<INT_PTR>(CreateDialogParamW(plugin.hDllInstance,
                    MAKEINTRESOURCEW(IDD_LIBRARY_RECOVERY), reinterpret_cast<HWND>(b), recoveryProc, 0));
            if (recoveryRoot && type == ML_MSG_CONFIG) {
                hostLibrary.select(recoveryRoot);
                return TRUE;
            }
            return 0;
        }
        if (type == ML_MSG_NAVIGATION_CONTEXTMENU) {
            NAVITEM item{};
            item.cbSize = sizeof(item);
            item.mask = NIMF_ITEMID;
            item.hItem = reinterpret_cast<HNAVITEM>(a);
            if (!item.hItem || !library(ML_IPC_NAVITEM_GETINFO, reinterpret_cast<WPARAM>(&item))) return FALSE;
            HWND owner = reinterpret_cast<HWND>(b);
            POINT point{static_cast<short>(LOWORD(c)), static_cast<short>(HIWORD(c))};
            if (point.x == -1 && point.y == -1) {
                NAVITEMGETRECT row{item.hItem, {}, TRUE};
                if (!library(ML_IPC_NAVITEM_GETRECT, reinterpret_cast<WPARAM>(&row))) return FALSE;
                point = {row.rc.left, row.rc.bottom};
                ClientToScreen(owner, &point);
            }
            return serverContextMenu(item.id, owner, point);
        }
        if (type == ML_MSG_TREE_ONCLICK && b == ML_ACTION_RCLICK) {
            const DWORD cursor = GetMessagePos();
            return serverContextMenu(static_cast<UINT_PTR>(a), plugin.hwndLibraryParent,
                                     {static_cast<short>(LOWORD(cursor)), static_cast<short>(HIWORD(cursor))});
        }
        if (type == wacup::libraryMenuBuild) {
            exportMenu.populate(plugin.hwndWinampParent, reinterpret_cast<HMENU>(c));
            return 0; // Let the other library plug-ins add their entries.
        }
        if (type == wacup::libraryMenuCommand && exportMenu.owns(a)) {
            exportConnections(plugin.hwndLibraryParent, plugin.hDllInstance, hostLibrary,
                              [](bool passwords) { return Settings::load().backup(passwords); });
            return TRUE;
        }
        if (type == ML_MSG_TREE_ONCREATEVIEW) {
            const auto target = std::exchange(app->sourceTarget, 0);
            if (target != static_cast<UINT_PTR>(a)) app->sourceQuerySelection.reset();
            auto entry = app->navigation.find(static_cast<UINT_PTR>(a));
            if (entry != app->navigation.end()) {
                if (app->serverBranches.empty()) {
                    app->sourceQuery.clear();
                    hostLibrary.highlightRows({});
                    return reinterpret_cast<INT_PTR>(CreateDialogW(plugin.hDllInstance,
                        MAKEINTRESOURCEW(IDD_LIBRARY_WELCOME), reinterpret_cast<HWND>(b), welcomeProc));
                }
                auto node = entry->second;
                if (target == entry->first) node.category = app->sourceCategory;
                else {
                    app->sourceQuery.clear();
                    app->sourceServers.clear();
                    app->sourceLibrary = node.library;
                    if (node.server) {
                        app->sourceServers.insert(node.server);
                        app->selectedServer = node.server;
                    }
                }
                app->sourceCategory = node.category;
                highlightSources();
                return reinterpret_cast<INT_PTR>(CreateDialogParamW(plugin.hDllInstance,
                    MAKEINTRESOURCEW(IDD_LIBRARY), reinterpret_cast<HWND>(b), viewProc,
                    reinterpret_cast<LPARAM>(&node)));
            }
            hostLibrary.highlightRows({});
        }
        if (type == ML_MSG_CONFIG) {
            configure(reinterpret_cast<HWND>(a), app->selectedServer);
            return TRUE;
        }
    } catch (const std::exception& error) { showError(plugin.hwndLibraryParent, error); }
    return 0;
}

} // namespace
} // namespace tangerine

extern "C" __declspec(dllexport) winampMediaLibraryPlugin* winampGetMediaLibraryPlugin() {
    return &tangerine::plugin;
}

extern "C" __declspec(dllexport) int __cdecl tangerineInputQueryV4(
    tangerine::InputRequest request, const wchar_t* filename, const wchar_t* field,
    wchar_t* dest, size_t capacity, HANDLE* lease, tangerine::SourceAttempts* attempts) {
    try { return tangerine::inputQuery(request, filename, field, dest, capacity, lease, attempts); }
    catch (...) { return 0; }
}
