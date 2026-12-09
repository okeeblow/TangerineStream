#include "library/scan_window.hpp"
#include "resources/resources.h"
#include "storage/store.hpp"
#include "catalog/browse_sort.hpp"
#include <algorithm>

namespace tangerine {
namespace {
std::wstring lastScanText(const std::string& timestamp) {
    const auto ticks = catalogTimestamp(timestamp);
    constexpr int64_t epoch = 116444736000000000;
    if (!ticks || *ticks < -epoch || *ticks > INT64_MAX - epoch) return L"Not reported";
    ULARGE_INTEGER win{};
    win.QuadPart = *ticks + epoch;
    FILETIME ft{win.LowPart, win.HighPart};
    SYSTEMTIME utc{}, local{};
    wchar_t date[128]{}, time[128]{};
    if (!FileTimeToSystemTime(&ft, &utc) || !SystemTimeToTzSpecificLocalTime(nullptr, &utc, &local) ||
        !GetDateFormatW(LOCALE_USER_DEFAULT, DATE_SHORTDATE, &local, nullptr, date, 128) ||
        !GetTimeFormatW(LOCALE_USER_DEFAULT, TIME_NOSECONDS, &local, nullptr, time, 128)) return L"Not reported";
    return std::wstring(date) + L"  " + time;
}
}

ScanWindow::~ScanWindow() {
    if (window_.frame) DestroyWindow(window_.frame);
}

void ScanWindow::open(HWND player, HWND owner, HINSTANCE module, const HostLibrary& library,
                      Store& store, HttpClient& http, const Server& server) {
    if (pending_.valid() && server.connectionRevision != server_.connectionRevision)
        throw Error("Wait for the previous scan request to finish.");
    server_ = server;
    player_ = player;
    module_ = module;
    library_ = &library;
    store_ = &store;
    http_ = &http;
    window_.show(player, owner, module, IDD_SERVER_ADMIN, dialog, reinterpret_cast<LPARAM>(this),
                 L"Server Administration \u2014 " + wide(server.name), 490, 255);
    if (!pending_.valid()) request(ScanCommand::status);
    else SetTimer(window_.form, 1, 111, nullptr);
}

void ScanWindow::controls() {
    const bool idle = !pending_.valid();
    EnableWindow(GetDlgItem(window_.form, IDC_SCAN_REFRESH), idle);
    for (int id : {IDC_QUICK_SCAN, IDC_FULL_SCAN})
        EnableWindow(GetDlgItem(window_.form, id), idle && canStart_);
}

void ScanWindow::request(ScanCommand command) {
    KillTimer(window_.form, 2);
    pending_ = std::async(std::launch::async, [store = store_, http = http_, expected = server_, command] {
        const auto account = store->server(expected.id);
        if (!store->networkAvailable(account.id) || account.connectionRevision != expected.connectionRevision)
            throw Error("The server connection changed. Reopen Server Administration.");
        return http->connect(account)->scanProgress(command);
    });
    if (command != ScanCommand::status) SetDlgItemTextW(window_.form, IDC_SCAN_STATE, L"Starting scan...");
    controls();
    SetTimer(window_.form, 1, 111, nullptr);
}

void ScanWindow::display(const ScanProgress& scan) {
    auto form = window_.form;
    std::wstring state = scan.running ? L"Scanning" : L"Idle";
    if (scan.running && !scan.scanType.empty()) state += L" (" + wide(scan.scanType) + L")";
    SetDlgItemTextW(form, IDC_SCAN_STATE, state.c_str());
    auto counts = std::to_wstring(scan.files) + (scan.files == 1 ? L" file" : L" files") + L", " +
                  std::to_wstring(scan.folders) + (scan.folders == 1 ? L" folder" : L" folders");
    SetDlgItemTextW(form, IDC_SCAN_COUNTS, counts.c_str());
    SetDlgItemTextW(form, IDC_SCAN_DATE, (L"Last scan: " + lastScanText(scan.lastScan)).c_str());
    auto note = wide(scan.error);
    if (note.empty() && !scan.canStart) note = L"Only a server administrator can start a scan.";
    SetDlgItemTextW(form, IDC_STATUS, note.c_str());
    canStart_ = !scan.running && scan.canStart;
    controls();
    if (IsWindowVisible(form)) SetTimer(form, 2, scan.running ? 1111 : 11111, nullptr);
}

void ScanWindow::layout() {
    auto form = window_.form;
    RECT rect{};
    GetClientRect(form, &rect);
    auto px = [dpi = windowDpi(form)](int n) { return MulDiv(n, dpi, 96); };
    const int pad = px(8), width = std::max(1, int(rect.right) - 2 * pad);
    const int management = rect.bottom - pad - px(26);
    const int bottom = management - pad - px(26), button = std::clamp((width - 2 * pad) / 3, 1, px(106));
    const int half = std::max(1,(width-pad)/2);
    MoveWindow(GetDlgItem(form,IDC_REGISTERED_PLAYERS),pad,management,half,px(26),TRUE);
    MoveWindow(GetDlgItem(form,IDC_TRANSCODING_PROFILES),2*pad+half,management,std::max(1,width-half-pad),px(26),TRUE);
    for (auto [id,y] : {std::pair{IDC_SCAN_STATE,8}, {IDC_SCAN_COUNTS,33}, {IDC_SCAN_DATE,55}})
        MoveWindow(GetDlgItem(form, id), pad, px(y), width, px(21), TRUE);
    MoveWindow(GetDlgItem(form, IDC_STATUS), pad, px(82), width, std::max(1,bottom - px(85)), TRUE);
    MoveWindow(GetDlgItem(form, IDC_SCAN_REFRESH), pad, bottom, button, px(26), TRUE);
    MoveWindow(GetDlgItem(form, IDC_QUICK_SCAN), width - 2 * button, bottom, button, px(26), TRUE);
    MoveWindow(GetDlgItem(form, IDC_FULL_SCAN), pad + width - button, bottom, button, px(26), TRUE);
}

INT_PTR CALLBACK ScanWindow::dialog(HWND form, UINT msg, WPARAM w, LPARAM l) {
    auto self = reinterpret_cast<ScanWindow*>(GetWindowLongPtrW(form, DWLP_USER));
    try {
        if (msg == WM_INITDIALOG) {
            self = reinterpret_cast<ScanWindow*>(l);
            self->window_.form = form;
            SetWindowLongPtrW(form, DWLP_USER, l);
            self->library_->skin(form, SKINNEDWND_TYPE_DIALOG, 0);
            for (auto child = GetWindow(form, GW_CHILD); child; child = GetWindow(child, GW_HWNDNEXT))
                self->library_->skin(child, SKINNEDWND_TYPE_AUTO, 0);
            self->layout();
            self->controls();
            return TRUE;
        }
        if (!self) return FALSE;
        if (msg == WM_COMMAND && HIWORD(w) == BN_CLICKED && (LOWORD(w) == IDC_REGISTERED_PLAYERS || LOWORD(w) == IDC_TRANSCODING_PROFILES)) {
            const bool players = LOWORD(w) == IDC_REGISTERED_PLAYERS;
            auto& window = players ? self->players_ : self->profiles_;
            window.open(players ? PlayerAdminPage::players : PlayerAdminPage::profiles, self->player_, form,
                        self->module_, *self->library_, *self->store_, *self->http_, self->server_);
            return TRUE;
        }
        if (msg == WM_SIZE || msg == 0x02e3) self->layout();
        if (msg == WM_NCDESTROY) { self->window_.form = nullptr; self->window_.frame = nullptr; }
        if (msg == WM_CLOSE || (msg == WM_COMMAND && LOWORD(w) == IDCANCEL)) {
            KillTimer(form, 2);
            ShowWindow(self->window_.frame, SW_HIDE);
            return TRUE;
        }
        if (msg == WM_TIMER && w == 2) {
            KillTimer(form, 2);
            if (IsWindowVisible(form) && !self->pending_.valid()) self->request(ScanCommand::status);
        }
        if (msg == WM_TIMER && w == 1 && self->pending_.valid() &&
            self->pending_.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
            KillTimer(form, 1);
            self->display(self->pending_.get());
        }
        if (msg == WM_COMMAND && !self->pending_.valid() && HIWORD(w) == BN_CLICKED) {
            if (LOWORD(w) == IDC_SCAN_REFRESH) self->request(ScanCommand::status);
            if (self->canStart_ && LOWORD(w) == IDC_QUICK_SCAN) self->request(ScanCommand::quick);
            if (self->canStart_ && LOWORD(w) == IDC_FULL_SCAN) self->request(ScanCommand::full);
        }
    } catch (const std::exception& error) {
        SetDlgItemTextW(form, IDC_SCAN_STATE, L"Scan status unavailable");
        SetDlgItemTextW(form, IDC_STATUS, wide(error.what()).c_str());
        if (self) { self->canStart_ = false; self->controls(); }
    }
    return FALSE;
}
}
