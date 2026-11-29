#include "catalog.hpp"
#include "library_sources.hpp"
#include "setup.hpp"
#include "source_selection.hpp"
#include "thinger.hpp"
#include "tangerine_product.h"

#include <cstring>
#include <fstream>
#include <iterator>
#include <memory>
#include <set>
#include <thread>

#include "studio/wac.h"
#include "studio/services/service.h"
#include "pledit/svc_pldir.h"
#include "pledit/playlist.h"
#include "common/metatags.h"
#include "bfc/db/multiqueryserver.h"
#include "bfc/rootwnd.h"

namespace {
using namespace tangerine::wasabi;
constexpr GUID componentId{0xe5325f6c, 0x524f, 0x4dc6, {0x86, 0xdb, 0xcf, 0xd5, 0xe4, 0xa8, 0xaf, 0xc7}};
constexpr wchar_t windowClass[] = L"TangerineStreamWasabi";
constexpr UINT catalogReady = WM_APP + 1;
constexpr UINT attachButtons = WM_APP + 2;
constexpr UINT showLibrary = WM_APP + 3;
constexpr UINT showSetup = WM_APP + 4;
constexpr UINT_PTR restoreLibrary = 1;
constexpr UINT_PTR selectSources = 2;
static_assert(WA_COMPONENT_VERSION == 7 && sizeof(void*) == 4, "The Wasabi component requires x86 and component ABI 7");

HINSTANCE module = nullptr;
ComponentAPI* host = nullptr;
HWND catalogWindow = nullptr;
std::thread worker;
std::atomic_bool stopping{false};
std::vector<SamplerTrack> completedTracks;
std::filesystem::path profile;
std::unique_ptr<Profiles> profiles;
bool refreshPending = false;
RootWnd* closingLibrary = nullptr;
HWND setupFrame = nullptr, setupFocus = nullptr;
ULONGLONG libraryCloseDeadline = 0;
ULONGLONG sourceSelectionDeadline = 0;

RootWnd* libraryWindow() {
    if (host->skinwnd_getNumByGuid(libraryWindowId)) return host->skinwnd_enumByGuid(libraryWindowId, 0);
    GUID id = libraryWindowId;
    const char* container = nullptr;
    int flags = 0, transient = 0, hidden = 0;
    RECT* animation = nullptr;
    int* created = nullptr; // Optional output added in WasabiPlayer 499g.
    void* args[] = {&id, &container, &flags, &animation, &transient, &hidden, &created};
    RootWnd* window = nullptr;
    host->_dispatch(ComponentAPI::SKINWND_CREATEBYGUID, &window, args, 7);
    return window;
}

RootWnd* openLibrary() {
    auto* window = libraryWindow();
    if (window) {
        auto* frame = window->getDesktopParent();
        if (!frame) frame = window;
        frame->setVisible(TRUE);
        frame->bringToFront();
        frame->setFocus();
    }
    return window;
}

void addToLibrary(const SamplerTrack& track) {
    const auto* file = track.playstring.c_str();
    const auto title = track.artist + " - " + track.title;
    host->metadb_addNewItem(file, title.c_str());
    auto setText = [file](const char* field, const std::string& value) {
        host->metadb_setMetaData(file, field, value.c_str(), static_cast<int>(value.size() + 1), MDT_STRINGZ);
    };
    setText(MT_ARTIST, track.artist);
    setText(MT_ALBUM, track.album);
    setText(MT_TITLE, track.title);
    setText(MT_NAME, title);
    host->metadb_setMetaData(file, MT_LENGTH, reinterpret_cast<const char*>(&track.durationMs), sizeof(int), MDT_TIME);
    host->metadb_setMetaData(file, MT_TRACK, reinterpret_cast<const char*>(&track.trackNumber), sizeof(int), MDT_INT);
}

void publish(const std::vector<SamplerTrack>& tracks) {
    if (tracks.empty()) return;
    for (const auto& track : tracks) addToLibrary(track);
    host->metadb_sync();
    // An open library keeps its current query until the host runs it again.
    for (int i = 0; i < host->skinwnd_getNumByGuid(libraryWindowId); ++i) {
        auto* window = host->skinwnd_enumByGuid(libraryWindowId, i);
        auto* results = window ? window->findWindowByInterface(multiQueryServerGuid) : nullptr;
        auto* query = results ? static_cast<MultiQueryServer*>(results->getInterface(multiQueryServerGuid)) : nullptr;
        if (query) query->mqs_onSubQueryChanged();
    }

    auto* factory = host->service_getServiceByGuid(svc_plDir::getServiceGuid());
    auto release = [](svc_plDir* service) { host->service_release(service); };
    std::unique_ptr<svc_plDir, decltype(release)> directory(
        factory ? static_cast<svc_plDir*>(factory->getInterface()) : nullptr, release);
    if (!directory) return;
    host->service_clientLock(directory.get());
    PlaylistHandle handle = INVALID_PLAYLIST_HANDLE;
    for (int i = 0; i < directory->getNumPlaylists(); ++i) {
        const auto candidate = directory->enumPlaylist(i);
        const char* label = directory->getPlaylistLabel(candidate);
        if (label && std::strcmp(label, TS_PRODUCT_NAME) == 0) {
            handle = candidate;
            break;
        }
    }
    const bool creating = handle == INVALID_PLAYLIST_HANDLE;
    if (creating) handle = directory->insertPlaylist(nullptr, TS_PRODUCT_NAME);
    auto* playlist = handle ? directory->getPlaylist(handle) : nullptr;
    if (!playlist) return;
    std::set<std::string> entries;
    for (int i = 0; i < playlist->getNumEntries(); ++i) {
        if (const char* file = playlist->enumItem(i)) entries.insert(file);
    }
    for (const auto& track : tracks) {
        if (entries.insert(track.playstring).second) playlist->addPlaylistItem(track.playstring.c_str());
    }
    if (creating) {
        directory->setAutoSave(handle, TRUE);
        if (host->core_getStatus(0) == 0) {
            directory->setCurrentlyOpen(handle);
            playlist->setCurrent(0);
        }
        libraryWindow();
    }
}

void refreshCatalog() {
    if (worker.joinable()) {
        stopping = true;
        refreshPending = true;
        return;
    }
    stopping = false;
    refreshPending = false;
    worker = std::thread([servers = profiles->enabledServers(), window = catalogWindow] {
        std::string failures;
        for (const auto& server : servers) {
            if (stopping) break;
            try {
                cacheAlbumSampler(profiles->catalogStore(), server.id, profiles->musicDirectory(server.id),
                                  profiles->albumSelection(server.id), stopping, completedTracks);
            } catch (const std::exception&) {
                failures += server.name + ": Could not refresh the album sampler. Check your connection and server setup.\n";
            }
        }
        const auto status = profile / L"Refresh status.txt";
        if (!stopping) {
            if (failures.empty()) {
                std::error_code ignored;
                std::filesystem::remove(status, ignored);
            } else std::ofstream(status) << failures;
        }
        PostMessageW(window, catalogReady, 0, 0);
    });
}

void profilesChanged() {
    KillTimer(catalogWindow, selectSources);
    detachSourceSelection(true);
    if (updateLibrarySources(host, *profiles) && host->main_getBuildNumber() == 488) {
        // Build 488's object directory sends no change events to an open library.
        if (host->skinwnd_getNumByGuid(libraryWindowId)) {
            auto* panel = host->skinwnd_enumByGuid(libraryWindowId, 0);
            if (panel && !closingLibrary) {
                closingLibrary = panel;
                setupFrame = GetActiveWindow();
                setupFocus = GetFocus();
                libraryCloseDeadline = GetTickCount64() + 1500;
                host->skinwnd_destroy(panel);
                SetTimer(catalogWindow, restoreLibrary, 60, nullptr);
            }
        }
    }
    refreshCatalog();
}

LRESULT CALLBACK receiveCatalog(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
    try {
        switch (message) {
        case catalogReady:
            if (!worker.joinable()) break;
            worker.join();
            if (!refreshPending && !stopping) publish(completedTracks);
            completedTracks.clear();
            if (refreshPending) refreshCatalog();
            break;
        case attachButtons: attachThingerButtons(); break;
        case showLibrary:
            if (!profiles) profiles = std::make_unique<Profiles>(profile);
            if (!profiles->enabledServers().empty()) {
                updateLibrarySources(host, *profiles);
                auto* library = openLibrary();
                if (library && (closingLibrary || !selectEnabledLibrarySources(host, library))) {
                    sourceSelectionDeadline = GetTickCount64() + 1500;
                    SetTimer(window, selectSources, 60, nullptr);
                }
                break;
            }
            [[fallthrough]];
        case showSetup:
            KillTimer(window, selectSources);
            if (!profiles) profiles = std::make_unique<Profiles>(profile);
            openServerSetup(host, module, *profiles, profilesChanged);
            break;
        case WM_TIMER: {
            if (wparam == selectSources) {
                bool finished = GetTickCount64() >= sourceSelectionDeadline;
                if (!closingLibrary) {
                    auto* library = host->skinwnd_getNumByGuid(libraryWindowId) ? host->skinwnd_enumByGuid(libraryWindowId, 0) : nullptr;
                    finished |= !library || selectEnabledLibrarySources(host, library);
                }
                if (finished) KillTimer(window, selectSources);
                break;
            }
            if (wparam != restoreLibrary) return DefWindowProcW(window, message, wparam, lparam);
            if (GetTickCount64() < libraryCloseDeadline && host->skinwnd_getNumByGuid(libraryWindowId) &&
                host->skinwnd_enumByGuid(libraryWindowId, 0) == closingLibrary) break;
            KillTimer(window, restoreLibrary);
            closingLibrary = nullptr;
            const bool editing = GetActiveWindow() == setupFrame && IsChild(setupFrame, setupFocus);
            openLibrary();
            if (editing) {
                SetActiveWindow(setupFrame);
                SetFocus(setupFocus);
            }
            break;
        }
        default: return DefWindowProcW(window, message, wparam, lparam);
        }
    } catch (const std::exception& error) {
        if (message == showSetup || message == showLibrary)
            MessageBoxW(host->main_getRootWnd()->gethWnd(), tangerine::wide(error.what()).c_str(),
                        L"Tangerine Stream server setup", MB_OK | MB_ICONERROR);
    }
    return 0;
}

void stop() {
    stopping = true;
    if (worker.joinable()) worker.join();
    completedTracks.clear();
    if (catalogWindow) {
        KillTimer(catalogWindow, restoreLibrary);
        KillTimer(catalogWindow, selectSources);
        closingLibrary = nullptr;
        disconnectThinger();
        closeServerSetup();
        DestroyWindow(catalogWindow);
        catalogWindow = nullptr;
        UnregisterClassW(windowClass, module);
    }
    if (host) releaseLibrarySources(host);
    profiles.reset();
}

void connectControls() {
    if (catalogWindow || !host) return;
    WNDCLASSW type{};
    type.hInstance = module;
    type.lpszClassName = windowClass;
    type.lpfnWndProc = receiveCatalog;
    if (!RegisterClassW(&type)) return;
    catalogWindow = CreateWindowExW(0, windowClass, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, module, nullptr);
    if (!catalogWindow) {
        UnregisterClassW(windowClass, module);
        return;
    }
    connectThinger(catalogWindow, attachButtons, showLibrary, showSetup);
}

void start() {
    connectControls();
    if (!catalogWindow) return;
    try {
        attachThingerButtons();
        if (!profiles) profiles = std::make_unique<Profiles>(profile);
        profilesChanged();
    } catch (const std::exception& error) { std::ofstream(profile / L"Refresh status.txt") << error.what(); }
}

class TangerineComponent final : public WaComponent {
    int _dispatch(int message, void* result, void** params, int count) override {
        switch (message) {
        case GETNAME: *static_cast<const char**>(result) = TS_PRODUCT_NAME; break;
        case GETGUID: *static_cast<GUID*>(result) = componentId; break;
        case GETHINSTANCE: *static_cast<HINSTANCE*>(result) = module; break;
        case SETHINSTANCE: module = *static_cast<HINSTANCE*>(params[0]); break;
        case REGISTERSERVICES: {
            host = *static_cast<ComponentAPI**>(params[0]);
            wchar_t executable[32768];
            const auto size = GetModuleFileNameW(nullptr, executable, std::size(executable));
            if (size && size < std::size(executable))
                profile = std::filesystem::path(executable).parent_path() / TS_PRODUCT_NAME_W;
            tangerine::wasabi::registerThinger(host);
            break;
        }
        case DEREGISTERSERVICES:
            stop();
            tangerine::wasabi::unregisterThinger();
            host = nullptr;
            break;
        case ONNOTIFY:
            if (count && *static_cast<int*>(params[0]) == WAC_NOTIFY_BEFORELOADINGSKINELEMENTS && !profile.empty()) {
                // The player can display the Thinger before the playlist service reaches ONAPPRUNNING.
                connectControls();
                try { tangerine::wasabi::loadThingerSkin(module, profile); }
                catch (const std::exception&) { }
            }
            if (count && *static_cast<int*>(params[0]) == WAC_NOTIFY_SKINGUILOADED)
                attachThingerButtons();
            // The Playlist Editor restores saved playlists at this run level.
            if (count >= 2 && *static_cast<int*>(params[0]) == WAC_NOTIFY_SERVICE_NOTIFY) {
                const auto event = *static_cast<int*>(params[1]);
                if (event == SvcNotify::ONSTARTUP && !profiles) {
                    // Build 488 reads the source directory when its library window is first created.
                    try {
                        profiles = std::make_unique<Profiles>(profile);
                        updateLibrarySources(host, *profiles);
                    } catch (const std::exception& error) { std::ofstream(profile / L"Refresh status.txt") << error.what(); }
                }
                if (event == SvcNotify::ONAPPRUNNING) start();
                if (event == SvcNotify::ONSHUTDOWN) stop();
            }
            *static_cast<int*>(result) = 0;
            break;
        case ONDESTROY: stop(); break;
        default: return 0;
        }
        return 1;
    }
};
TangerineComponent component;
} // namespace

extern "C" __declspec(dllexport) UINT WAC_getVersion() { return WA_COMPONENT_VERSION; }
extern "C" __declspec(dllexport) int WAC_init(HINSTANCE instance) {
    module = instance;
    return TRUE;
}
extern "C" __declspec(dllexport) WaComponent* WAC_enumComponent(int index) {
    return index == 0 ? &component : nullptr;
}
