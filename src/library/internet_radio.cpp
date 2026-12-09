#include "library/internet_radio.hpp"
#include "host/host_player.hpp"
#include "resources/resources.h"
#include "storage/store.hpp"
#include <algorithm>

namespace tangerine {
InternetRadioWindow::~InternetRadioWindow() {
    if (window_.frame) DestroyWindow(window_.frame);
}

void InternetRadioWindow::open(HWND player, HWND owner, HINSTANCE module, const HostLibrary& library,
                               const HostPlayer& host, Store& store, HttpClient& http, const Server& server) {
    const bool changed = server.connectionRevision != server_.connectionRevision;
    if (changed && request_.valid()) throw Error("Wait for the previous server request to finish.");
    const bool reload = changed || !window_.form || !IsWindowVisible(window_.frame);
    library_ = &library;
    player_ = &host;
    store_ = &store;
    http_ = &http;
    server_ = server;
    window_.show(player, owner, module, IDD_INTERNET_RADIO, dialog, reinterpret_cast<LPARAM>(this),
                 L"Internet Radio \u2014 " + wide(server.name), 520, 310);
    if (reload && !request_.valid()) refresh();
    else if (request_.valid()) SetTimer(window_.form, 1, 111, nullptr);
}

void InternetRadioWindow::refresh() {
    auto form = window_.form;
    ListView_DeleteAllItems(GetDlgItem(form, IDC_RESULTS));
    stations_.clear();
    SetDlgItemTextW(form, IDC_STATUS, L"Loading stations...");
    request_ = std::async(std::launch::async, [store = store_, http = http_, server = server_] {
        auto account = store->server(server.id);
        if (!store->networkAvailable(account.id) || account.connectionRevision != server.connectionRevision)
            throw Error("The server connection changed. Reopen Internet Radio.");
        return http->connect(account)->radioStations();
    });
    updateButtons();
    SetTimer(form, 1, 111, nullptr);
}

void InternetRadioWindow::playback(bool enqueue) {
    int row = ListView_GetNextItem(GetDlgItem(window_.form, IDC_RESULTS), -1, LVNI_SELECTED);
    if (row < 0 || static_cast<size_t>(row) >= stations_.size()) return;
    const auto url = wide(stations_[row].streamUrl), title = wide(stations_[row].name);
    if (!enqueue) player_->clearPlaylist();
    player_->enqueue(url.c_str(), title.c_str(), -1);
    if (!enqueue) player_->startPlayback();
}

void InternetRadioWindow::updateButtons() {
    HWND form = window_.form;
    const bool selected = !request_.valid() && ListView_GetSelectedCount(GetDlgItem(form, IDC_RESULTS));
    EnableWindow(GetDlgItem(form, IDC_PLAY), selected);
    EnableWindow(GetDlgItem(form, IDC_ENQUEUE), selected);
    EnableWindow(GetDlgItem(form, IDC_REFRESH_RADIO), !request_.valid());
}

void InternetRadioWindow::layout() {
    auto form = window_.form, list = GetDlgItem(form, IDC_RESULTS);
    RECT rect{};
    GetClientRect(form, &rect);
    const auto dpi = windowDpi(form);
    auto px = [dpi](int n) { return MulDiv(n, dpi, 96); };
    const int pad = px(7), width = std::max(1, int(rect.right) - 2 * pad);
    const int height = px(26), bottom = rect.bottom - pad - height;
    const int button = std::clamp((width - 2 * pad) / 3, 1, px(94));
    const int status = bottom - px(29);
    MoveWindow(list, pad, pad, width, std::max(1, status - 2 * pad), TRUE);
    const int columns = std::max(2, width - systemMetricForDpi(SM_CXVSCROLL, dpi) - px(4));
    ListView_SetColumnWidth(list, 0, columns * 3 / 5);
    ListView_SetColumnWidth(list, 1, columns - columns * 3 / 5);
    MoveWindow(GetDlgItem(form, IDC_STATUS), pad, status, width, px(23), TRUE);
    MoveWindow(GetDlgItem(form, IDC_REFRESH_RADIO), pad, bottom, button, height, TRUE);
    MoveWindow(GetDlgItem(form, IDC_PLAY), width - 2 * button, bottom, button, height, TRUE);
    MoveWindow(GetDlgItem(form, IDC_ENQUEUE), pad + width - button, bottom, button, height, TRUE);
}

INT_PTR CALLBACK InternetRadioWindow::dialog(HWND form, UINT msg, WPARAM w, LPARAM l) {
    auto self = reinterpret_cast<InternetRadioWindow*>(GetWindowLongPtrW(form, DWLP_USER));
    HWND list = GetDlgItem(form, IDC_RESULTS);
    try {
        if (msg == WM_INITDIALOG) {
            self = reinterpret_cast<InternetRadioWindow*>(l);
            self->window_.form = form;
            SetWindowLongPtrW(form, DWLP_USER, l);
            self->library_->skin(form, SKINNEDWND_TYPE_DIALOG, 0);
            for (auto child = GetWindow(form, GW_CHILD); child; child = GetWindow(child, GW_HWNDNEXT))
                self->library_->skin(child, SKINNEDWND_TYPE_AUTO, 0);
            ListView_SetExtendedListViewStyle(list, LVS_EX_FULLROWSELECT | LVS_EX_LABELTIP | LVS_EX_DOUBLEBUFFER);
            LVCOLUMNW column{};
            column.mask = LVCF_TEXT;
            column.pszText = const_cast<wchar_t*>(L"Station");
            ListView_InsertColumn(list, 0, &column);
            column.pszText = const_cast<wchar_t*>(L"Stream host");
            ListView_InsertColumn(list, 1, &column);
            self->layout();
            self->updateButtons();
            return TRUE;
        }
        if (!self) return FALSE;
        if (msg == WM_SIZE || msg == 0x02e3 /* WM_DPICHANGED_AFTERPARENT */) self->layout();
        if (msg == WM_NCDESTROY) { self->window_.form = nullptr; self->window_.frame = nullptr; }
        if (msg == WM_CLOSE || (msg == WM_COMMAND && LOWORD(w) == IDCANCEL)) {
            ShowWindow(self->window_.frame, SW_HIDE);
            return TRUE;
        }
        if (msg == WM_TIMER && self->request_.valid() &&
            self->request_.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
            KillTimer(form, 1);
            self->stations_ = self->request_.get();
            int row = 0;
            for (auto& station : self->stations_) {
                auto name = wide(station.name);
                LVITEMW item{};
                item.mask = LVIF_TEXT;
                item.iItem = row;
                item.pszText = name.data();
                ListView_InsertItem(list, &item);
                ListView_SetItemText(list, row, 1, station.host.data());
                ++row;
            }
            auto count = row ? std::to_wstring(row) + (row == 1 ? L" station" : L" stations") : L"No playable stations.";
            SetDlgItemTextW(form, IDC_STATUS, count.c_str());
            self->updateButtons();
        }
        if (msg == WM_NOTIFY && reinterpret_cast<NMHDR*>(l)->hwndFrom == list) {
            const auto code = reinterpret_cast<NMHDR*>(l)->code;
            if (code == LVN_ITEMCHANGED) self->updateButtons();
            if (code == NM_RETURN || (code == NM_DBLCLK && reinterpret_cast<NMITEMACTIVATE*>(l)->iItem >= 0))
                self->playback(false);
        }
        if (msg == WM_COMMAND && HIWORD(w) == BN_CLICKED && !self->request_.valid()) {
            if (LOWORD(w) == IDC_REFRESH_RADIO) self->refresh();
            if (LOWORD(w) == IDC_PLAY || LOWORD(w) == IDC_ENQUEUE) self->playback(LOWORD(w) == IDC_ENQUEUE);
        }
    } catch (const std::exception& error) {
        SetDlgItemTextW(form, IDC_STATUS, wide(error.what()).c_str());
        if (self) self->updateButtons();
    }
    return FALSE;
}
}
