#include "library/saved_queue.hpp"
#include "host/host_player.hpp"
#include "playback/playback.hpp"
#include "storage/store.hpp"
#include "resources/resources.h"
#include <algorithm>

namespace tangerine {
namespace {
bool sameQueue(const SavedPlayQueue& a, const SavedPlayQueue& b) {
    return a.currentIndex == b.currentIndex && a.positionMs == b.positionMs &&
        std::equal(a.tracks.begin(), a.tracks.end(), b.tracks.begin(), b.tracks.end(),
                   [](const Track& x, const Track& y) { return x.id == y.id; });
}
}

SavedQueueWindow::~SavedQueueWindow() {
    if (window_.frame) DestroyWindow(window_.frame);
}

void SavedQueueWindow::open(HWND player, HWND owner, HINSTANCE module, const HostLibrary& library,
                            const HostPlayer& host, Store& store, HttpClient& http, Playback& playback, const Server& account) {
    const bool pending = request_.valid();
    if (pending && account.connectionRevision != account_.connectionRevision)
        throw Error("Wait for the previous queue request to finish.");
    const bool reload = !window_.form || !IsWindowVisible(window_.frame) || account.connectionRevision != account_.connectionRevision;
    if (!pending) {
        player_ = player;
        library_ = &library;
        host_ = &host;
        store_ = &store;
        http_ = &http;
        playback_ = &playback;
        account_ = account;
    }
    window_.show(player, owner, module, IDD_SAVED_QUEUE, dialog, reinterpret_cast<LPARAM>(this),
                 L"Saved Play Queue \u2014 " + wide(account.name), 570, 335);
    if (pending) SetTimer(window_.form, 1, 111, nullptr);
    else if (reload) start(Action::refresh);
}

std::vector<std::wstring> SavedQueueWindow::playerFiles() const {
    const auto count = SendMessageW(player_, WM_WA_IPC, 0, IPC_GETLISTLENGTH);
    std::vector<std::wstring> files;
    for (int i = 0; i < count; ++i) files.push_back(host_->playlistFile(i));
    return files;
}

void SavedQueueWindow::buttons() {
    auto form = window_.form;
    const bool ready = loaded_ && !request_.valid();
    EnableWindow(GetDlgItem(form, IDC_SAVE_PLAYER_QUEUE), ready);
    EnableWindow(GetDlgItem(form, IDC_RESTORE_PLAYER_QUEUE), ready && !queue_.tracks.empty());
    EnableWindow(GetDlgItem(form, IDC_QUEUE_REFRESH), !request_.valid());
    SetDlgItemTextW(form, IDC_SAVE_PLAYER_QUEUE, confirmation_ == Action::save ? L"Confirm &save" : L"&Save WACUP queue");
    SetDlgItemTextW(form, IDC_RESTORE_PLAYER_QUEUE, confirmation_ == Action::restore ? L"Confirm &restore" : L"&Restore and play");
    SetDlgItemTextW(form, IDC_QUEUE_REFRESH, confirmation_ == Action::refresh ? L"Re&fresh" : L"&Cancel");
}

void SavedQueueWindow::selectAction(Action next) {
    if (request_.valid()) return;
    if (next == Action::refresh || confirmation_ == next) {
        start(next);
        return;
    }
    confirmation_ = next;
    const auto prompt = next == Action::restore ? L"Replace the WACUP playlist and resume at the saved position?" :
        SendMessageW(player_, WM_WA_IPC, 0, IPC_GETLISTLENGTH) ? L"Replace this account's saved queue with the WACUP playlist?" :
        L"The WACUP playlist is empty. Clear this account's saved queue?";
    SetDlgItemTextW(window_.form, IDC_STATUS, prompt);
    buttons();
}

void SavedQueueWindow::start(Action next) {
    confirmation_ = Action::refresh;
    action_ = next;
    const int index = std::max(0, host_->playlistIndex());
    const int positionMs = host_->playbackState() ? std::max(0, host_->playbackPositionMs()) : 0;
    auto files = next == Action::refresh ? std::vector<std::wstring>{} : playerFiles();
    if (next == Action::refresh) loaded_ = false;
    applyRestore_ = next == Action::restore;
    if (applyRestore_) beforeRestore_ = files;
    auto expected = next == Action::refresh ? SavedPlayQueue{} : queue_;
    request_ = std::async(std::launch::async, [this, next, files = std::move(files), index, positionMs,
        expected = std::move(expected), account = account_, ansi = !host_->unicode()] {
        auto current = store_->server(account.id);
        if (current.connectionRevision != account.connectionRevision || !store_->networkAvailable(account.id))
            throw Error("The server connection changed. Reopen Saved Play Queue.");
        auto api = http_->connect(current);
        Result result;
        result.queue = api->savedQueue();
        if (next != Action::refresh && !sameQueue(expected, result.queue))
            throw Error("Another player changed the saved queue. Refresh before continuing.");
        if (next == Action::save) {
            std::vector<std::string> ids;
            for (const auto& file : files) {
                auto key = playback_->key(file);
                auto track = key ? store_->track(key) : Track{};
                if (!track.key || track.server != account.id)
                    throw Error("Only tracks from this server can be saved. The saved queue was not changed.");
                ids.push_back(std::move(track.id));
            }
            api->saveQueue(ids, index, positionMs);
            result.queue = api->savedQueue();
        } else if (next == Action::restore) {
            BrowsePage page;
            page.tracks = std::move(result.queue.tracks);
            store_->rememberPage(account.id, {BrowseKind::tracks, {}, {}}, false, 0, page);
            for (const auto& track : page.tracks) {
                if (!track.key || (track.metadata.missing && !track.bytes))
                    throw Error("The saved queue contains an unavailable track. The WACUP playlist was not changed.");
                result.files.push_back(playback_->playlistFile(track, ansi));
                result.titles.push_back(wide(playlistTitle(track)));
            }
            result.queue.tracks = std::move(page.tracks);
        }
        return result;
    });
    SetDlgItemTextW(window_.form, IDC_STATUS, next == Action::save ? L"Saving the queue..." : L"Reading the saved queue...");
    buttons();
    SetTimer(window_.form, 1, 111, nullptr);
}

void SavedQueueWindow::finish() {
    if (!request_.valid() || request_.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
    KillTimer(window_.form, 1);
    auto result = request_.get();
    queue_ = std::move(result.queue);
    loaded_ = true;
    HWND list = GetDlgItem(window_.form, IDC_RESULTS);
    ListView_SetItemCountEx(list, static_cast<int>(queue_.tracks.size()), 0);
    InvalidateRect(list, nullptr, FALSE);
    if (queue_.currentIndex >= 0) {
        ListView_SetItemState(list, queue_.currentIndex, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
        ListView_EnsureVisible(list, queue_.currentIndex, FALSE);
    }
    auto count = queue_.tracks.size();
    std::wstring status = count ? std::to_wstring(count) + (count == 1 ? L" track" : L" tracks") : L"No saved queue.";
    if (count) {
        int seconds = queue_.positionMs / 1000;
        status += L"   |   Track " + std::to_wstring(queue_.currentIndex + 1) + L" at " + std::to_wstring(seconds / 60) +
            (seconds % 60 < 10 ? L":0" : L":") + std::to_wstring(seconds % 60);
    }
    if (action_ == Action::restore && applyRestore_ && IsWindowVisible(window_.form)) {
        if (store_->server(account_.id).connectionRevision != account_.connectionRevision)
            throw Error("The server connection changed. Reopen Saved Play Queue.");
        if (playerFiles() != beforeRestore_) throw Error("The WACUP playlist changed. Restore again to replace it.");
        if (result.files.empty() || queue_.currentIndex < 0) throw Error("The saved queue is empty.");
        host_->clearPlaylist();
        for (size_t i = 0; i < result.files.size(); ++i)
            host_->enqueue(result.files[i].c_str(), result.titles[i].c_str(), queue_.tracks[i].duration ? queue_.tracks[i].duration : -1);
        SendMessageW(player_, WM_WA_IPC, queue_.currentIndex, IPC_SETPLAYLISTPOS);
        SendMessageW(player_, WM_COMMAND, 40045, 0); // Winamp's Play button starts the selected row.
        if (queue_.positionMs && SendMessageW(player_, WM_WA_IPC, queue_.positionMs, IPC_JUMPTOTIME) != 0)
            status = L"Queue restored. The player could not seek to the saved position.";
    }
    beforeRestore_.clear();
    SetDlgItemTextW(window_.form, IDC_STATUS, status.c_str());
    buttons();
}

void SavedQueueWindow::layout() {
    auto form = window_.form, list = GetDlgItem(form, IDC_RESULTS);
    RECT rect{};
    GetClientRect(form, &rect);
    const auto dpi = windowDpi(form);
    auto px = [dpi](int n) { return MulDiv(n, dpi, 96); };
    const int pad = px(7), width = std::max(1, int(rect.right) - 2 * pad);
    const int height = px(26), bottom = rect.bottom - pad - height, status = bottom - px(29);
    const int button = std::clamp((width - 2 * pad) / 3, 1, px(148));
    MoveWindow(list, pad, pad, width, std::max(1, status - 2 * pad), TRUE);
    const int columns = std::max(2, width - systemMetricForDpi(SM_CXVSCROLL, dpi) - px(4));
    ListView_SetColumnWidth(list, 0, columns * 3 / 5);
    ListView_SetColumnWidth(list, 1, columns - columns * 3 / 5);
    MoveWindow(GetDlgItem(form, IDC_STATUS), pad, status, width, px(23), TRUE);
    MoveWindow(GetDlgItem(form, IDC_QUEUE_REFRESH), pad, bottom, std::min(button, px(91)), height, TRUE);
    MoveWindow(GetDlgItem(form, IDC_SAVE_PLAYER_QUEUE), width - 2 * button, bottom, button, height, TRUE);
    MoveWindow(GetDlgItem(form, IDC_RESTORE_PLAYER_QUEUE), pad + width - button, bottom, button, height, TRUE);
}

INT_PTR CALLBACK SavedQueueWindow::dialog(HWND form, UINT msg, WPARAM w, LPARAM l) {
    auto self = reinterpret_cast<SavedQueueWindow*>(GetWindowLongPtrW(form, DWLP_USER));
    HWND list = GetDlgItem(form, IDC_RESULTS);
    try {
        if (msg == WM_INITDIALOG) {
            self = reinterpret_cast<SavedQueueWindow*>(l);
            self->window_.form = form;
            SetWindowLongPtrW(form, DWLP_USER, l);
            self->library_->skin(form, SKINNEDWND_TYPE_DIALOG, 0);
            for (auto child = GetWindow(form, GW_CHILD); child; child = GetWindow(child, GW_HWNDNEXT))
                self->library_->skin(child, SKINNEDWND_TYPE_AUTO, 0);
            ListView_SetExtendedListViewStyle(list, LVS_EX_FULLROWSELECT | LVS_EX_LABELTIP | LVS_EX_DOUBLEBUFFER);
            LVCOLUMNW column{};
            column.mask = LVCF_TEXT;
            column.pszText = const_cast<wchar_t*>(L"Title");
            ListView_InsertColumn(list, 0, &column);
            column.pszText = const_cast<wchar_t*>(L"Artist");
            ListView_InsertColumn(list, 1, &column);
            self->layout();
            self->buttons();
            return TRUE;
        }
        if (!self) return FALSE;
        if (msg == WM_SIZE || msg == 0x02e3 /* WM_DPICHANGED_AFTERPARENT */) self->layout();
        if (msg == WM_NCDESTROY) {
            self->applyRestore_ = false;
            self->window_.form = nullptr;
            self->window_.frame = nullptr;
        }
        if (msg == WM_CLOSE || (msg == WM_COMMAND && LOWORD(w) == IDCANCEL)) {
            self->applyRestore_ = false;
            self->confirmation_ = Action::refresh;
            ShowWindow(self->window_.frame, SW_HIDE);
            return TRUE;
        }
        if (msg == WM_TIMER) self->finish();
        if (msg == WM_NOTIFY && reinterpret_cast<NMHDR*>(l)->code == LVN_GETDISPINFOW) {
            auto& item = reinterpret_cast<NMLVDISPINFOW*>(l)->item;
            if ((item.mask & LVIF_TEXT) && item.iItem >= 0 && static_cast<size_t>(item.iItem) < self->queue_.tracks.size()) {
                const auto& track = self->queue_.tracks[item.iItem];
                lstrcpynW(item.pszText, wide(item.iSubItem ? track.artist : track.title).c_str(), item.cchTextMax);
            }
        }
        if (msg == WM_COMMAND && HIWORD(w) == BN_CLICKED) {
            if (LOWORD(w) == IDC_QUEUE_REFRESH) self->selectAction(Action::refresh);
            if (LOWORD(w) == IDC_SAVE_PLAYER_QUEUE) self->selectAction(Action::save);
            if (LOWORD(w) == IDC_RESTORE_PLAYER_QUEUE) self->selectAction(Action::restore);
        }
    } catch (const std::exception& error) {
        if (self) { self->confirmation_ = Action::refresh; self->buttons(); }
        SetDlgItemTextW(form, IDC_STATUS, wide(error.what()).c_str());
    }
    return FALSE;
}
}
