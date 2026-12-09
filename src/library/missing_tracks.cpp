#include "library/missing_tracks.hpp"
#include "catalog/sync.hpp"
#include "resources/resources.h"
#include "ui/dpi.hpp"
#include "storage/store.hpp"
#include <algorithm>

namespace tangerine {

MissingTracksWindow::~MissingTracksWindow() {
    if (window_.frame) DestroyWindow(window_.frame);
}

void MissingTracksWindow::open(HWND player, HWND owner, HINSTANCE module, const HostLibrary& library,
                               Store& store, HttpClient& http, CatalogSync& catalog, const Server& server) {
    if (window_.form && request_.valid() && server.connectionRevision != server_.connectionRevision)
        throw Error("Wait for the previous server request to finish.");
    bool refresh = !window_.form || !IsWindowVisible(window_.frame) || server.connectionRevision != server_.connectionRevision;
    library_ = &library;
    http_ = &http;
    store_ = &store;
    catalog_ = &catalog;
    server_ = server;
    window_.show(player, owner, module, IDD_MISSING_TRACKS, dialog, reinterpret_cast<LPARAM>(this),
                 L"Missing Tracks \u2014 " + wide(server.name), 600, 360);
    if (refresh && !request_.valid()) load(window_.form);
    else if (request_.valid()) SetTimer(window_.form, 1, 111, nullptr);
}

void MissingTracksWindow::controls(HWND form) {
    const bool busy = request_.valid();
    const bool confirming = !confirmation_.empty();
    auto list = GetDlgItem(form, IDC_RESULTS);
    ShowWindow(GetDlgItem(form, IDC_CLEAR_ALL_MISSING), confirming ? SW_HIDE : SW_SHOWNA);
    EnableWindow(GetDlgItem(form, IDC_CLEAR_ALL_MISSING), !busy && !tracks_.empty());
    EnableWindow(GetDlgItem(form, IDC_REFRESH_MISSING), !busy);
    EnableWindow(GetDlgItem(form, IDC_CLEAR_MISSING), !busy && (confirming || ListView_GetSelectedCount(list)));
    SetDlgItemTextW(form, IDC_REFRESH_MISSING, confirming ? L"&Cancel" : L"&Refresh");
    SetDlgItemTextW(form, IDC_CLEAR_MISSING, confirming ? L"&Confirm clear" : L"Clear &selected");
}

void MissingTracksWindow::showCount(HWND form) {
    auto count = tracks_.size();
    auto label = count ? std::to_wstring(count) + (count == 1 ? L" missing track" : L" missing tracks") : L"No missing tracks.";
    SetDlgItemTextW(form, IDC_STATUS, label.c_str());
}

void MissingTracksWindow::load(HWND form, std::vector<std::string> ids) {
    SetDlgItemTextW(form, IDC_STATUS, ids.empty() ? L"Loading missing tracks..." : L"Clearing selected records...");
    confirmation_.clear();
    request_ = std::async(std::launch::async, [store = store_, http = http_, catalog = catalog_, server = server_, ids = std::move(ids)] {
        if (!store->networkAvailable(server.id)) throw Error("The server is offline.");
        auto account = store->server(server.id);
        if (account.connectionRevision != server.connectionRevision)
            throw Error("The server connection changed. Reopen Missing Tracks.");
        auto api = http->connect(account);
        if (!ids.empty()) {
            try { api->clearMissingTracks(ids); }
            catch (...) {
                // A previous batch may already have succeeded.
                catalog->missingTracksCleared(account, ids);
                throw;
            }
            catalog->missingTracksCleared(account, ids);
        }
        return api->missingTracks();
    });
    controls(form);
    SetTimer(form, 1, 111, nullptr);
}

void MissingTracksWindow::layout(HWND form) {
    RECT rect{};
    GetClientRect(form, &rect);
    auto px = [dpi = windowDpi(form)](int n) { return MulDiv(n, dpi, 96); };
    const int pad = px(7), button = px(112), height = px(26);
    const int width = std::max(1, int(rect.right) - 2 * pad);
    const int bottom = rect.bottom - pad - height;
    const int status = bottom - px(41);
    auto list = GetDlgItem(form, IDC_RESULTS);
    MoveWindow(list, pad, pad, width, std::max(1, status - 2 * pad), TRUE);
    ListView_SetColumnWidth(list, 0, width / 3);
    ListView_SetColumnWidth(list, 1, std::max(1, width - width / 3 - systemMetricForDpi(SM_CXVSCROLL, windowDpi(form)) - 4));
    MoveWindow(GetDlgItem(form, IDC_STATUS), pad, status, width, px(40), TRUE);
    const int buttonWidth = std::min(button, std::max(1, (width - 2 * pad) / 3));
    MoveWindow(GetDlgItem(form, IDC_REFRESH_MISSING), pad, bottom, buttonWidth, height, TRUE);
    MoveWindow(GetDlgItem(form, IDC_CLEAR_MISSING), pad + width - buttonWidth, bottom, buttonWidth, height, TRUE);
    MoveWindow(GetDlgItem(form, IDC_CLEAR_ALL_MISSING), width - 2 * buttonWidth, bottom, buttonWidth, height, TRUE);
}

INT_PTR CALLBACK MissingTracksWindow::dialog(HWND form, UINT msg, WPARAM w, LPARAM l) {
    auto self = reinterpret_cast<MissingTracksWindow*>(GetWindowLongPtrW(form, DWLP_USER));
    auto list = GetDlgItem(form, IDC_RESULTS);
    try {
        if (msg == WM_INITDIALOG) {
            self = reinterpret_cast<MissingTracksWindow*>(l);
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
            column.pszText = const_cast<wchar_t*>(L"Last known path");
            ListView_InsertColumn(list, 1, &column);
            self->layout(form);
            return TRUE;
        }
        if (!self) return FALSE;
        constexpr UINT dpiChangedAfterParent = 0x02e3;
        if (msg == WM_SIZE || msg == dpiChangedAfterParent) self->layout(form);
        if (msg == WM_NCDESTROY) { self->window_.form = nullptr; self->window_.frame = nullptr; }
        if (msg == WM_CLOSE || (msg == WM_COMMAND && LOWORD(w) == IDCANCEL)) {
            self->confirmation_.clear();
            ShowWindow(self->window_.frame, SW_HIDE);
            return TRUE;
        }
        if (msg == WM_TIMER && self->request_.valid() &&
            self->request_.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
            KillTimer(form, 1);
            ListView_DeleteAllItems(list);
            self->tracks_.clear();
            self->tracks_ = self->request_.get();
            int index = 0;
            for (const auto& track : self->tracks_) {
                auto title = wide(track.title);
                LVITEMW item{};
                item.mask = LVIF_TEXT;
                item.iItem = index;
                item.pszText = title.data();
                ListView_InsertItem(list, &item);
                if (auto path = track.metadata.tags.find("path"); path != track.metadata.tags.end()) {
                    auto label = wide(path->second);
                    ListView_SetItemText(list, index, 1, label.data());
                }
                ++index;
            }
            self->showCount(form);
            self->controls(form);
        }
        if (msg == WM_NOTIFY && reinterpret_cast<NMHDR*>(l)->code == LVN_ITEMCHANGED) {
            auto& change = *reinterpret_cast<NMLISTVIEW*>(l);
            if (((change.uOldState ^ change.uNewState) & LVIS_SELECTED) && !self->confirmation_.empty()) {
                self->confirmation_.clear();
                self->showCount(form);
            }
            self->controls(form);
        }
        if (msg == WM_COMMAND && HIWORD(w) == BN_CLICKED && !self->request_.valid()) {
            if (LOWORD(w) == IDC_REFRESH_MISSING) {
                if (self->confirmation_.empty()) self->load(form);
                else {
                    self->confirmation_.clear();
                    self->showCount(form);
                    self->controls(form);
                }
            }
            if (LOWORD(w) == IDC_CLEAR_MISSING || LOWORD(w) == IDC_CLEAR_ALL_MISSING) {
                if (!self->confirmation_.empty()) self->load(form, std::move(self->confirmation_));
                else {
                    if (LOWORD(w) == IDC_CLEAR_ALL_MISSING) {
                        for (const auto& track : self->tracks_) self->confirmation_.push_back(track.id);
                    } else {
                        for (int row = -1; (row = ListView_GetNextItem(list, row, LVNI_SELECTED)) >= 0;)
                            self->confirmation_.push_back(self->tracks_.at(row).id);
                    }
                    if (self->confirmation_.empty()) return TRUE;
                    auto count = self->confirmation_.size();
                    auto prompt = L"Permanently clear " + std::to_wstring(count) +
                        (count == 1 ? L" record" : L" records") + L" from this server, including ratings, play counts, and playlist references?";
                    SetDlgItemTextW(form, IDC_STATUS, prompt.c_str());
                    self->controls(form);
                    SetFocus(GetDlgItem(form, IDC_REFRESH_MISSING));
                }
            }
        }
    } catch (const std::exception& error) {
        SetDlgItemTextW(form, IDC_STATUS, wide(error.what()).c_str());
        if (self) self->controls(form);
    }
    return FALSE;
}
}
