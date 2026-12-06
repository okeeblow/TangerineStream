#include "library/jukebox_dialog.hpp"
#include "catalog/collection.hpp"
#include "host/host_library.hpp"
#include "resources/resources.h"
#include "storage/store.hpp"
#include "ui/dialog_form.hpp"
#include <algorithm>
#include <commctrl.h>

namespace tangerine {
namespace {
using namespace std::chrono_literals;
using Command = std::function<void(ServerApi&)>;
constexpr UINT_PTR completionTimer = 1, refreshTimer = 2;

struct JukeboxDialog {
    const HostLibrary& library;
    Store& store;
    HttpClient& http;
    Server account;
    std::shared_ptr<const JukeboxSelection> selection;
    std::future<JukeboxQueue>& request;
    JukeboxQueue queue;
    bool ready = false;
    bool sendingCommand = false;

    void controls(HWND form) const {
        const bool enabled = ready && !sendingCommand;
        const int row = ListView_GetNextItem(GetDlgItem(form, IDC_JUKEBOX_QUEUE), -1, LVNI_SELECTED);
        EnableWindow(GetDlgItem(form, IDC_PLAY), enabled && !queue.entries.empty());
        EnableWindow(GetDlgItem(form, IDC_JUKEBOX_PAUSE), enabled && queue.playing);
        EnableWindow(GetDlgItem(form, IDC_JUKEBOX_REMOVE), enabled && row >= 0);
        EnableWindow(GetDlgItem(form, IDC_JUKEBOX_ADD), enabled &&
                     (!selection->songs.empty() || !selection->collections.empty()));
        EnableWindow(GetDlgItem(form, IDC_JUKEBOX_VOLUME), enabled);
        EnableWindow(GetDlgItem(form, IDC_JUKEBOX_REFRESH), !request.valid());
    }

    void read(HWND form, Command command = {}) {
        sendingCommand = static_cast<bool>(command);
        request = std::async(std::launch::async, [previous = std::move(request), profile = account,
                &store = store, &http = http, checkRole = !ready, command = std::move(command)] {
            // Finish a pending refresh or a command accepted before the previous window closed.
            if (previous.valid()) previous.wait();
            if (!store.networkAvailable(profile.id)) throw Error("The server is offline.");
            auto account = store.server(profile.id);
            if (account.url != profile.url || account.user != profile.user)
                throw Error("The server connection changed. Reopen the jukebox.");
            auto api = http.connect(account);
            if (checkRole && !api->hasJukeboxRole())
                throw Error("Jukebox playback is disabled on this server or unavailable to this account.");
            if (command) command(*api);
            return api->jukeboxQueue();
        });
        SetTimer(form, completionTimer, 60, nullptr);
        controls(form);
    }

    void display(HWND form, JukeboxQueue latest) {
        HWND list = GetDlgItem(form, IDC_JUKEBOX_QUEUE);
        const bool changed = !std::equal(queue.entries.begin(), queue.entries.end(),
            latest.entries.begin(), latest.entries.end(), [](const Track& a, const Track& b) {
                return a.id == b.id && a.title == b.title && a.artist == b.artist;
            });
        if (changed) {
            const int selected = ListView_GetNextItem(list, -1, LVNI_SELECTED);
            const int common = static_cast<int>(std::min(queue.entries.size(), latest.entries.size()));
            if (selected >= 0 && (selected >= common || queue.entries[selected].id != latest.entries[selected].id))
                ListView_SetItemState(list, selected, 0, LVIS_SELECTED | LVIS_FOCUSED);
        }
        queue = std::move(latest);
        if (changed) {
            ListView_SetItemCountEx(list, static_cast<int>(queue.entries.size()), LVSICF_NOSCROLL);
            ListView_SetColumnWidth(list, 0, LVSCW_AUTOSIZE_USEHEADER);
            InvalidateRect(list, nullptr, FALSE);
        }
        std::wstring status = queue.entries.empty() ? L"The server queue is empty." : L"Stopped";
        if (queue.currentIndex >= 0 && static_cast<size_t>(queue.currentIndex) < queue.entries.size()) {
            status = queue.playing ? L"Playing" : queue.positionSeconds ? L"Paused" : L"Stopped";
            status += L" " + std::to_wstring(queue.currentIndex + 1) + L" of " + std::to_wstring(queue.entries.size());
            status += L"  \u00b7  " + wide(playlistTitle(queue.entries[queue.currentIndex]));
            if (queue.positionSeconds) {
                const int sec = queue.positionSeconds % 60;
                status += L"  (" + std::to_wstring(queue.positionSeconds / 60) + (sec < 10 ? L":0" : L":") +
                          std::to_wstring(sec) + L")";
            }
        }
        SetDlgItemTextW(form, IDC_STATUS, status.c_str());
        if (GetCapture() != GetDlgItem(form, IDC_JUKEBOX_VOLUME)) {
            SendDlgItemMessageW(form, IDC_JUKEBOX_VOLUME, TBM_SETPOS, TRUE, queue.volumePercent);
            SetDlgItemTextW(form, IDC_JUKEBOX_PERCENT, (std::to_wstring(queue.volumePercent) + L"%").c_str());
        }
    }

    void complete(HWND form) {
        if (!request.valid() || request.wait_for(0s) != std::future_status::ready) return;
        KillTimer(form, completionTimer);
        auto latest = request.get();
        display(form, std::move(latest));
        sendingCommand = false;
        ready = true;
        controls(form);
    }

    void act(HWND form, int id) {
        const auto list = GetDlgItem(form, IDC_JUKEBOX_QUEUE);
        const int row = ListView_GetNextItem(list, -1, LVNI_SELECTED);
        if (!IsWindowEnabled(GetDlgItem(form, id))) return;
        if (id == IDC_JUKEBOX_REFRESH) { read(form); return; }
        if (!ready || sendingCommand) return;
        if (id == IDC_JUKEBOX_ADD) {
            read(form, [items = selection, &store = store, &http = http, server = account.id](ServerApi& api) {
                auto ids = items->songs;
                for (const auto& target : items->collections) {
                    // A server playlist can include tracks that have not been indexed locally.
                    auto tracks = target.kind == BrowseKind::playlistTracks && target.library.empty()
                        ? api.browse(target, {}, 0).tracks
                        : resolveCollectionTracks(store, http, target, OfflineTracks::all);
                    for (const auto& track : tracks) ids.push_back(track.id);
                }
                if (!store.networkAvailable(server)) throw Error("The server is offline.");
                api.addToJukebox(ids);
            });
        } else if (id == IDC_JUKEBOX_VOLUME) {
            int percent = static_cast<int>(SendDlgItemMessageW(form, id, TBM_GETPOS, 0, 0));
            read(form, [percent](ServerApi& api) { api.setJukeboxVolume(percent); });
        } else if (id == IDC_JUKEBOX_PAUSE) {
            read(form, [](ServerApi& api) { api.playJukebox(false); });
        } else if (id == IDC_PLAY || id == IDC_JUKEBOX_REMOVE) {
            if (row < 0 && id == IDC_JUKEBOX_REMOVE) return;
            const auto expected = row < 0 ? std::string{} : queue.entries.at(row).id;
            read(form, [row, expected, id](ServerApi& api) {
                // Another listener can edit this shared queue between refreshes.
                auto current = api.jukeboxQueue();
                if (row >= 0 && (static_cast<size_t>(row) >= current.entries.size() || current.entries[row].id != expected))
                    throw Error("The server queue changed. Refresh it and select the track again.");
                if (id == IDC_JUKEBOX_REMOVE) { api.removeFromJukebox(row); return; }
                if (current.entries.empty()) return;
                const int index = row >= 0 ? row : std::max(0, current.currentIndex);
                if (current.currentIndex != index) api.skipJukebox(index);
                api.playJukebox(true);
            });
        }
    }
};

INT_PTR CALLBACK jukeboxForm(HWND form, UINT msg, WPARAM w, LPARAM l) {
    auto* remote = reinterpret_cast<JukeboxDialog*>(GetWindowLongPtrW(form, DWLP_USER));
    try {
        if (msg == WM_INITDIALOG) {
            remote = reinterpret_cast<JukeboxDialog*>(l);
            SetWindowLongPtrW(form, DWLP_USER, l);
            SetWindowTextW(GetParent(form), (L"Jukebox \u2014 " + wide(remote->account.name)).c_str());
            remote->library.skin(form, SKINNEDWND_TYPE_DIALOG, 0);
            for (HWND child = GetWindow(form, GW_CHILD); child; child = GetWindow(child, GW_HWNDNEXT))
                if (GetDlgCtrlID(child) != IDC_JUKEBOX_VOLUME) remote->library.skin(child, SKINNEDWND_TYPE_AUTO, 0);
            const auto list = GetDlgItem(form, IDC_JUKEBOX_QUEUE);
            ListView_SetExtendedListViewStyle(list, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER | LVS_EX_LABELTIP);
            LVCOLUMNW column{};
            column.mask = LVCF_WIDTH;
            ListView_InsertColumn(list, 0, &column);
            SendDlgItemMessageW(form, IDC_JUKEBOX_VOLUME, TBM_SETRANGE, TRUE, MAKELPARAM(0, 100));
            SetTimer(form, refreshTimer, 5000, nullptr);
            remote->read(form);
            return TRUE;
        }
        if (!remote) return FALSE;
        if (msg == WM_COMMAND) {
            if (LOWORD(w) == IDCANCEL) EndDialog(GetParent(form), IDCANCEL);
            else remote->act(form, LOWORD(w));
            return TRUE;
        }
        if (msg == WM_TIMER) {
            if (w == completionTimer) remote->complete(form);
            if (w == refreshTimer && remote->ready && !remote->request.valid()) remote->read(form);
            return TRUE;
        }
        if (msg == WM_NOTIFY) {
            const auto& notice = *reinterpret_cast<NMHDR*>(l);
            if (notice.idFrom != IDC_JUKEBOX_QUEUE) return FALSE;
            if (notice.code == LVN_GETDISPINFOW) {
                auto& item = reinterpret_cast<NMLVDISPINFOW*>(l)->item;
                if (item.mask & LVIF_TEXT && item.iItem >= 0 && static_cast<size_t>(item.iItem) < remote->queue.entries.size()) {
                    auto label = std::to_wstring(item.iItem + 1) + L".  " + wide(playlistTitle(remote->queue.entries[item.iItem]));
                    lstrcpynW(item.pszText, label.c_str(), item.cchTextMax);
                }
                return TRUE;
            }
            if (notice.code == LVN_ITEMCHANGED || notice.code == LVN_ODSTATECHANGED) remote->controls(form);
            if ((notice.code == NM_DBLCLK && reinterpret_cast<NMITEMACTIVATE*>(l)->iItem >= 0) ||
                (notice.code == LVN_KEYDOWN && reinterpret_cast<NMLVKEYDOWN*>(l)->wVKey == VK_RETURN))
                remote->act(form, IDC_PLAY);
        }
        if (msg == WM_HSCROLL && reinterpret_cast<HWND>(l) == GetDlgItem(form, IDC_JUKEBOX_VOLUME)) {
            const auto volume = SendDlgItemMessageW(form, IDC_JUKEBOX_VOLUME, TBM_GETPOS, 0, 0);
            SetDlgItemTextW(form, IDC_JUKEBOX_PERCENT, (std::to_wstring(volume) + L"%").c_str());
            if (LOWORD(w) == TB_ENDTRACK) remote->act(form, IDC_JUKEBOX_VOLUME);
            return TRUE;
        }
    } catch (const std::exception& e) {
        remote->ready = remote->sendingCommand = false;
        SetDlgItemTextW(form, IDC_STATUS, wide(e.what()).c_str());
        remote->controls(form);
    }
    return FALSE;
}
}

void JukeboxController::open(HWND owner, HINSTANCE module, const HostLibrary& library, Store& store,
                             HttpClient& http, const Server& account, JukeboxSelection selection) {
    JukeboxDialog remote{library, store, http, account, std::make_shared<JukeboxSelection>(std::move(selection)), request_, {}};
    if (showDialogForm(owner, IDD_JUKEBOX, {module, IDD_JUKEBOX_FORM, jukeboxForm, reinterpret_cast<LPARAM>(&remote)}) == -1)
        throw Error("Windows could not open the jukebox.");
}
}
