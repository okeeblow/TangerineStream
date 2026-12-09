#include "library/share_window.hpp"
#include "catalog/browse_sort.hpp"
#include "resources/resources.h"
#include "storage/store.hpp"
#include "ui/dialog_form.hpp"
#include <algorithm>
#include <cstdio>

namespace tangerine {
namespace {
std::optional<SYSTEMTIME> localTime(std::optional<int64_t> ticks) {
    constexpr int64_t epoch = 116444736000000000;
    if (!ticks || *ticks < -epoch || *ticks > INT64_MAX - epoch) return {};
    ULARGE_INTEGER value{};
    value.QuadPart = *ticks + epoch;
    FILETIME file{value.LowPart,value.HighPart};
    SYSTEMTIME utc{}, local{};
    if (!FileTimeToSystemTime(&file, &utc) || !SystemTimeToTzSpecificLocalTime(nullptr, &utc, &local)) return {};
    return local;
}

std::optional<SYSTEMTIME> localExpiry(const std::string& timestamp) {
    return localTime(catalogTimestamp(timestamp));
}

std::string changedExpiry(HWND form, const std::string& previous) {
    if (!IsDlgButtonChecked(form, IDC_SHARE_EXPIRES)) return previous;
    SYSTEMTIME date{}, time{}, utc{};
    if (DateTime_GetSystemtime(GetDlgItem(form, IDC_SHARE_DATE), &date) != GDT_VALID ||
        DateTime_GetSystemtime(GetDlgItem(form, IDC_SHARE_TIME), &time) != GDT_VALID)
        throw Error("Choose an expiration date and time.");
    date.wHour = time.wHour;
    date.wMinute = time.wMinute;
    date.wSecond = time.wSecond;
    if (auto original = localExpiry(previous); original && original->wYear == date.wYear &&
        original->wMonth == date.wMonth && original->wDay == date.wDay && original->wHour == date.wHour &&
        original->wMinute == date.wMinute && original->wSecond == date.wSecond) return previous;
    if (!TzSpecificLocalTimeToSystemTime(nullptr, &date, &utc)) throw Error("Invalid local expiration time.");
    char result[40];
    std::snprintf(result, sizeof(result), "%04u-%02u-%02uT%02u:%02u:%02uZ",
                  utc.wYear, utc.wMonth, utc.wDay, utc.wHour, utc.wMinute, utc.wSecond);
    return result;
}
}

ShareWindow::~ShareWindow() {
    if (window_.frame) DestroyWindow(window_.frame);
}

void ShareWindow::open(HWND player, HWND owner, HINSTANCE module, const HostLibrary& library,
                       Store& store, HttpClient& http, const Server& server) {
    const bool changed = server.connectionRevision != server_.connectionRevision;
    if (pending_.valid() && changed) throw Error("Wait for the previous share request to finish.");
    const bool reload = changed || !window_.form || !IsWindowVisible(window_.frame);
    library_ = &library;
    store_ = &store;
    http_ = &http;
    server_ = server;
    INITCOMMONCONTROLSEX controls{sizeof(controls), ICC_DATE_CLASSES};
    if (!InitCommonControlsEx(&controls)) throw Error("Windows could not initialize the date picker.");
    window_.show(player, owner, module, IDD_SHARE_MANAGER, dialog, reinterpret_cast<LPARAM>(this),
                 L"Share Management \u2014 " + wide(server.name), 615, 400);
    if (pending_.valid()) SetTimer(window_.form, 1, 111, nullptr);
    else if (reload) request(Action::refresh);
}

const ManagedShare* ShareWindow::selected() const {
    const int row = ListView_GetNextItem(GetDlgItem(window_.form, IDC_SHARE_LIST), -1, LVNI_SELECTED);
    return row >= 0 && size_t(row) < shares_.size() ? &shares_[row] : nullptr;
}

void ShareWindow::request(Action action) {
    if (pending_.valid()) return;
    auto form = window_.form;
    ManagedShare share;
    if (const auto* current = selected()) share = *current;
    if (action != Action::refresh && (!ready_ || share.id.empty())) return;
    selectedId_ = share.id;
    if (action == Action::save) {
        share.description = utf8(dialogText(form, IDC_SHARE_DESC));
        share.downloadable = IsDlgButtonChecked(form, IDC_SHARE_DOWNLOAD) == BST_CHECKED;
        share.expiresAt = changedExpiry(form, share.expiresAt);
    }
    confirmId_.clear();
    ready_ = false;
    pending_ = std::async(std::launch::async, [store = store_, http = http_, expected = server_, action, share = std::move(share)] {
        auto account = store->server(expected.id);
        if (!store->networkAvailable(account.id) || account.connectionRevision != expected.connectionRevision)
            throw Error("The server connection changed. Reopen Share Management.");
        auto api = http->connect(account);
        if (action == Action::save) api->saveShare(share);
        else if (action == Action::revoke) api->revokeShare(share);
        return api->managedShares();
    });
    SetDlgItemTextW(form, IDC_STATUS, action == Action::save ? L"Saving share..." :
                    action == Action::revoke ? L"Revoking share..." : L"Loading shares...");
    controls();
    SetTimer(form, 1, 111, nullptr);
}

void ShareWindow::display(std::vector<ManagedShare> shares) {
    auto form = window_.form, list = GetDlgItem(form, IDC_SHARE_LIST);
    populating_ = true;
    ListView_DeleteAllItems(list);
    shares_ = std::move(shares);
    int selectRow = 0;
    for (size_t i = 0; i < shares_.size(); ++i) {
        const auto& s = shares_[i];
        auto title = wide(!s.description.empty() ? s.description : !s.contents.empty() ? s.contents : s.id);
        auto owner = wide(s.owner);
        LVITEMW item{};
        item.mask = LVIF_TEXT;
        item.iItem = static_cast<int>(i);
        item.pszText = title.data();
        ListView_InsertItem(list, &item);
        ListView_SetItemText(list, item.iItem, 1, owner.data());
        if (s.id == selectedId_) selectRow = item.iItem;
    }
    if (!shares_.empty()) {
        ListView_SetItemState(list, selectRow, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
        ListView_EnsureVisible(list, selectRow, FALSE);
    }
    populating_ = false;
    ready_ = true;
    select();
}

void ShareWindow::select() {
    auto form = window_.form;
    confirmId_.clear();
    const auto* share = selected();
    SetDlgItemTextW(form, IDC_SHARE_DESC, share ? wide(share->description).c_str() : L"");
    SetDlgItemTextW(form, IDC_URL, share ? wide(share->url).c_str() : L"");
    CheckDlgButton(form, IDC_SHARE_DOWNLOAD, share && share->downloadable ? BST_CHECKED : BST_UNCHECKED);
    bool expires = share && !share->expiresAt.empty();
    CheckDlgButton(form, IDC_SHARE_EXPIRES, expires ? BST_CHECKED : BST_UNCHECKED);
    SYSTEMTIME date{};
    GetLocalTime(&date);
    if (expires) {
        auto local = localExpiry(share->expiresAt);
        if (local) date = *local;
        else { ready_ = false; SetDlgItemTextW(form, IDC_STATUS, L"Navidrome returned an unreadable expiration time."); }
    } else {
        // Checking Expires without changing the picker should leave time to use the link.
        using Ticks = std::chrono::duration<int64_t, std::ratio<1,10000000>>;
        const auto nextWeek = std::chrono::system_clock::now() + std::chrono::days(7);
        if (auto suggested = localTime(std::chrono::duration_cast<Ticks>(nextWeek.time_since_epoch()).count()))
            date = *suggested;
    }
    DateTime_SetSystemtime(GetDlgItem(form, IDC_SHARE_DATE), GDT_VALID, &date);
    DateTime_SetSystemtime(GetDlgItem(form, IDC_SHARE_TIME), GDT_VALID, &date);
    if (ready_) {
        auto count = shares_.size();
        auto status = count ? std::to_wstring(count) + (count == 1 ? L" share" : L" shares") : L"No shared links.";
        SetDlgItemTextW(form, IDC_STATUS, status.c_str());
    }
    controls();
}

void ShareWindow::controls() {
    auto form = window_.form;
    auto share = selected();
    bool edit = share && ready_ && !pending_.valid();
    bool confirming = !confirmId_.empty();
    EnableWindow(GetDlgItem(form, IDC_SHARE_LIST), !pending_.valid());
    for (int id : {IDC_SHARE_DESC, IDC_SHARE_SAVE}) EnableWindow(GetDlgItem(form, id), edit && !confirming);
    EnableWindow(GetDlgItem(form, IDC_SHARE_DOWNLOAD), edit && !confirming && share->downloadsEnabled);
    EnableWindow(GetDlgItem(form, IDC_COPY_LINK), edit && !share->url.empty());
    EnableWindow(GetDlgItem(form, IDC_SHARE_REVOKE), edit);
    EnableWindow(GetDlgItem(form, IDC_SHARE_REFRESH), !pending_.valid());
    // Navidrome accepts a new expiry but ignores attempts to unset one.
    EnableWindow(GetDlgItem(form, IDC_SHARE_EXPIRES), edit && !confirming && share->expiresAt.empty());
    for (int id : {IDC_SHARE_DATE, IDC_SHARE_TIME})
        EnableWindow(GetDlgItem(form, id), edit && !confirming && IsDlgButtonChecked(form, IDC_SHARE_EXPIRES));
    SetDlgItemTextW(form, IDC_SHARE_REVOKE, confirming ? L"Confirm &revoke" : L"&Revoke");
    SetDlgItemTextW(form, IDC_SHARE_REFRESH, confirming ? L"&Cancel" : L"&Refresh");
}

void ShareWindow::layout() {
    auto form = window_.form;
    const auto dpi = windowDpi(form);
    auto px = [dpi](int u) { return MulDiv(u, dpi, 96); };
    RECT r{};
    GetClientRect(form, &r);
    const int pad = px(8), width = std::max(1,int(r.right) - 2 * pad);
    const int h = px(25), step = h + pad;
    const int bottom = r.bottom - pad - h, desc = bottom - 4 * step;
    auto place = [&](int id,int x,int y,int w,int height) { MoveWindow(GetDlgItem(form,id), x,y,std::max(1,w),std::max(1,height),TRUE); };
    place(IDC_SHARE_LIST,pad,pad,width,desc - 2 * pad);
    const int label = std::min(px(86),width / 4), field = label + 2 * pad;
    const int button = std::clamp((width - 2 * pad) / 3,1,px(108));
    const int cols = std::max(2, width - systemMetricForDpi(SM_CXVSCROLL, dpi) - px(4));
    auto list = GetDlgItem(form,IDC_SHARE_LIST);
    ListView_SetColumnWidth(list,0,cols * 2 / 3);
    ListView_SetColumnWidth(list,1,cols - cols * 2 / 3);
    place(IDC_SHARE_DESC_LABEL,pad,desc + px(4),label,h);
    place(IDC_SHARE_DESC,field,desc,width + pad - field,h);
    place(IDC_SHARE_LINK_LABEL,pad,desc + step + px(4),label,h);
    place(IDC_URL,field,desc + step,width - field - button,h);
    place(IDC_COPY_LINK,pad + width - button,desc + step,button,h);
    const int exp = desc + 2 * step, part = std::max(1, (width - label - 4 * pad) / 3);
    place(IDC_SHARE_EXPIRES,pad,exp,label,h);
    place(IDC_SHARE_DATE,field,exp,part,h);
    place(IDC_SHARE_TIME,field + part + pad,exp,part,h);
    place(IDC_SHARE_DOWNLOAD,field + 2 * (part + pad),exp,width + pad - field - 2 * (part + pad),h);
    place(IDC_STATUS,pad,desc + 3 * step,width,h);
    place(IDC_SHARE_REFRESH,pad,bottom,button,h);
    place(IDC_SHARE_REVOKE,width - 2 * button,bottom,button,h);
    place(IDC_SHARE_SAVE,pad + width - button,bottom,button,h);
}

INT_PTR CALLBACK ShareWindow::dialog(HWND form, UINT msg, WPARAM w, LPARAM l) {
    auto self = reinterpret_cast<ShareWindow*>(GetWindowLongPtrW(form, DWLP_USER));
    try {
        if (msg == WM_INITDIALOG) {
            self = reinterpret_cast<ShareWindow*>(l);
            self->window_.form = form;
            SetWindowLongPtrW(form, DWLP_USER, l);
            self->library_->skin(form, SKINNEDWND_TYPE_DIALOG, 0);
            for (auto child = GetWindow(form, GW_CHILD); child; child = GetWindow(child,GW_HWNDNEXT))
                self->library_->skin(child, SKINNEDWND_TYPE_AUTO, 0);
            auto list = GetDlgItem(form, IDC_SHARE_LIST);
            ListView_SetExtendedListViewStyle(list,LVS_EX_FULLROWSELECT | LVS_EX_LABELTIP | LVS_EX_DOUBLEBUFFER);
            LVCOLUMNW col{};
            col.mask = LVCF_TEXT;
            col.pszText = const_cast<wchar_t*>(L"Share");
            ListView_InsertColumn(list,0,&col);
            col.pszText = const_cast<wchar_t*>(L"Owner");
            ListView_InsertColumn(list,1,&col);
            self->layout();
            self->controls();
            return TRUE;
        }
        if (!self) return FALSE;
        if (msg == WM_SIZE || msg == 0x02e3) self->layout();
        if (msg == WM_NCDESTROY) { self->window_.form = nullptr; self->window_.frame = nullptr; }
        if (msg == WM_CLOSE || (msg == WM_COMMAND && LOWORD(w) == IDCANCEL)) {
            self->confirmId_.clear();
            ShowWindow(self->window_.frame, SW_HIDE);
            return TRUE;
        }
        if (msg == WM_TIMER && self->pending_.valid() && self->pending_.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
            KillTimer(form, 1);
            self->display(self->pending_.get());
        }
        if (msg == WM_NOTIFY && reinterpret_cast<NMHDR*>(l)->code == LVN_ITEMCHANGED &&
            reinterpret_cast<NMHDR*>(l)->idFrom == IDC_SHARE_LIST && !self->populating_) {
            auto& changed = *reinterpret_cast<NMLISTVIEW*>(l);
            if ((changed.uOldState ^ changed.uNewState) & LVIS_SELECTED) self->select();
        }
        if (msg == WM_COMMAND && HIWORD(w) == BN_CLICKED && !self->pending_.valid()) {
            switch (LOWORD(w)) {
            case IDC_SHARE_EXPIRES: self->controls(); break;
            case IDC_SHARE_REFRESH:
                if (self->confirmId_.empty()) self->request(Action::refresh);
                else { self->confirmId_.clear(); self->select(); }
                break;
            case IDC_SHARE_SAVE: self->request(Action::save); break;
            case IDC_COPY_LINK:
                SendDlgItemMessageW(form, IDC_URL, EM_SETSEL, 0, -1);
                SendDlgItemMessageW(form, IDC_URL, WM_COPY, 0, 0);
                break;
            case IDC_SHARE_REVOKE:
                if (auto s = self->selected(); s && self->ready_) {
                    if (self->confirmId_ == s->id) self->request(Action::revoke);
                    else {
                        self->confirmId_ = s->id;
                        SetDlgItemTextW(form, IDC_STATUS, L"Revoke the selected link? It will stop working immediately.");
                        self->controls();
                        SetFocus(GetDlgItem(form, IDC_SHARE_REFRESH));
                    }
                }
                break;
            }
        }
    } catch (const std::exception& error) {
        SetDlgItemTextW(form, IDC_STATUS, wide(error.what()).c_str());
        if (self) self->controls();
    }
    return FALSE;
}
}
