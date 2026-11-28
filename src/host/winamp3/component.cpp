#include "catalog.hpp"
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
using tangerine::winamp3::SamplerTrack;
constexpr GUID componentId{0xe5325f6c, 0x524f, 0x4dc6, {0x86, 0xdb, 0xcf, 0xd5, 0xe4, 0xa8, 0xaf, 0xc7}};
constexpr GUID libraryWindowId{0x6b0edf80, 0xc9a5, 0x11d3, {0x9f, 0x26, 0x00, 0xc0, 0x4f, 0x39, 0xff, 0xc6}};
constexpr wchar_t windowClass[] = L"TangerineStreamWasabi";
constexpr UINT catalogReady = WM_APP + 1;
static_assert(WA_COMPONENT_VERSION == 7 && sizeof(void*) == 4, "Winamp3 uses the x86 ABI 7 component interface");

HINSTANCE module = nullptr;
ComponentAPI* host = nullptr;
HWND catalogWindow = nullptr;
std::thread worker;
std::atomic_bool stopping{false};
std::vector<SamplerTrack> completedTracks;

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
        directory->setCurrentlyOpen(handle);
        playlist->setCurrent(0);
        // The toggle call has the same signature in both ABI 7 hosts.
        if (!host->skinwnd_getNumByGuid(libraryWindowId)) host->skinwnd_toggleByGuid(libraryWindowId);
    }
}

LRESULT CALLBACK receiveCatalog(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
    if (message != catalogReady) return DefWindowProcW(window, message, wparam, lparam);
    if (worker.joinable()) {
        worker.join();
        if (host && !stopping) publish(completedTracks);
        completedTracks.clear();
    }
    return 0;
}

void refresh(const std::filesystem::path& profile, HWND window) {
    auto status = profile / L"Refresh status.txt";
    try {
        tangerine::winamp3::cacheAlbumSampler(profile, stopping, completedTracks);
        std::error_code ignored;
        std::filesystem::remove(status, ignored);
    } catch (const std::exception&) {
        if (!stopping) {
            std::ofstream(status) << "Could not finish the album sampler. Check preview.ini, the saved "
                                     "Windows credential, and the server connection.\n";
        }
    }
    if (!stopping) PostMessageW(window, catalogReady, 0, 0);
}

void stop() {
    stopping = true;
    if (worker.joinable()) worker.join();
    completedTracks.clear();
    if (catalogWindow) {
        DestroyWindow(catalogWindow);
        catalogWindow = nullptr;
        UnregisterClassW(windowClass, module);
    }
}

void start() {
    if (catalogWindow || !host) return;
    wchar_t executable[32768];
    const auto length = GetModuleFileNameW(nullptr, executable, std::size(executable));
    if (!length || length == std::size(executable)) return;
    auto profile = std::filesystem::path(executable).parent_path() / TS_PRODUCT_NAME_W;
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
    stopping = false;
    try {
        worker = std::thread(refresh, std::move(profile), catalogWindow);
    } catch (const std::system_error&) {
        stop();
    }
}

class TangerineComponent final : public WaComponent {
    int _dispatch(int message, void* result, void** params, int count) override {
        switch (message) {
        case GETNAME: *static_cast<const char**>(result) = TS_PRODUCT_NAME; break;
        case GETGUID: *static_cast<GUID*>(result) = componentId; break;
        case GETHINSTANCE: *static_cast<HINSTANCE*>(result) = module; break;
        case SETHINSTANCE: module = *static_cast<HINSTANCE*>(params[0]); break;
        case REGISTERSERVICES: host = *static_cast<ComponentAPI**>(params[0]); break;
        case DEREGISTERSERVICES:
            stop();
            host = nullptr;
            break;
        case ONNOTIFY:
            // The Playlist Editor restores saved playlists at this run level.
            if (count >= 2 && *static_cast<int*>(params[0]) == WAC_NOTIFY_SERVICE_NOTIFY &&
                *static_cast<int*>(params[1]) == SvcNotify::ONAPPRUNNING) start();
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
