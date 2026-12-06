#include "host/jump_to_file.hpp"
#include "catalog/sync.hpp"
#include "catalog/jump_search.hpp"
#include "host/host_library.hpp"
#include "storage/store.hpp"
#include <Winamp/wa_dlg.h>
#include <api/service/waservicefactory.h>
#include "ui/dpi.hpp"
#include "ui/list_scroll.hpp"
#include <commctrl.h>
#include <algorithm>
#include <utility>
#include <memory>

namespace tangerine {
namespace {
// Winamp's built-in dialog and JTFE share the search and results control IDs.
constexpr int nativeQuery = 1206, nativeList = 1122;
constexpr int jumpButton = 4918, queueButton = 4919, moveButton = 4920, queueMode = 4933;
constexpr UINT jumpCommand = 40194; // WINAMP_JUMPFILE
constexpr UINT_PTR jumpSubclass = 0x7153;
constexpr int sourceId = 0x7154, resultsId = 0x7155;
constexpr wchar_t songSearchTitle[] = L"Jump To Song";

HWND library, player;
HINSTANCE module;
HHOOK keyboardHook;
UINT readyMessage;
UINT_PTR discoveryTimer;
ULONGLONG deadline;
Store* catalog;
HostLibrary* hostLibrary;
int (*locateTrack)(Id);

bool classIs(HWND hwnd, const wchar_t* wanted) {
    wchar_t name[64]{};
    return GetClassNameW(hwnd, name, 64) && !_wcsicmp(name, wanted);
}

std::wstring caption(HWND window) {
    std::wstring text(GetWindowTextLengthW(window) + 1, L'\0');
    text.resize(GetWindowTextW(window, text.data(), static_cast<int>(text.size())));
    return text;
}

RECT bounds(HWND window, HWND parent) {
    RECT r{};
    GetWindowRect(window, &r);
    MapWindowPoints(nullptr, parent, reinterpret_cast<POINT*>(&r), 2);
    return r;
}

// Wasabi skins draw the container name. WM_SETTEXT only changes the HWND caption.
// Dispatch IDs from Wasabi's api_wnd.h and api_window.h, omitted from the packaged SDK.
void setSkinTitle(HWND frame, const wchar_t* title) {
    constexpr GUID windowService = {0xabb8fbc7, 0x6255, 0x4d41, {0xac,0xab,0xd3,0xd6,0x1d,0xdd,0x74,0xee}};
    constexpr int rootWndFromOSHandle = 65, invalidate = 2100, setWindowTitle = 7120;
    auto* services = hostApiServices(player);
    auto* factory = services ? services->service_getServiceByGuid(windowService) : nullptr;
    auto* windows = factory ? static_cast<Dispatchable*>(factory->getInterface(FALSE)) : nullptr;
    if (!windows) return;
    Dispatchable* layout = nullptr;
    void* handleArgs[] = {&frame};
    windows->_dispatch(rootWndFromOSHandle, &layout, handleArgs, 1);
    if (layout) {
        void* titleArgs[] = {&title};
        layout->_dispatch(setWindowTitle, nullptr, titleArgs, 1);
        // The inactive skin can retain the old title's pixels until its next resize.
        layout->_dispatch(invalidate, nullptr, nullptr, 0);
    }
    factory->releaseInterface(windows);
}

struct Dialog {
    HWND window, edit, list, label, source = nullptr, results = nullptr;
    bool invoking = false, nativeSource = false;
    Id scope = 0;
    std::string libraryId;
    std::wstring nativeModeCaption, scopeCaption = L"Search: All servers...";
    std::wstring nativeTitle, nativeJumpCaption, nativeSearchLabel;
    const wchar_t* searchLabel = L"Search for text";
    HWND embedFrame = nullptr, skinFrame = nullptr;
    void setTitle(const wchar_t* title) const {
        SetWindowTextW(window, title);
        if (embedFrame && IsChild(embedFrame, window)) SetWindowTextW(embedFrame, title);
        if (skinFrame && GetAncestor(window, GA_ROOT) == skinFrame) setSkinTitle(skinFrame, title);
    }
    COLORREF color(int index, int fallback) const {
        auto proc = SendMessageW(library, WM_ML_IPC, 1, ML_IPC_SKIN_WADLG_GETFUNC);
        return static_cast<UINT_PTR>(proc) > 1 ? reinterpret_cast<int (__cdecl*)(int)>(proc)(index) : GetSysColor(fallback);
    }
    std::vector<SearchScope> scopes;
    std::map<Id,std::uint64_t> trackRevisions;
    std::vector<JumpMatch> rows;
    std::unique_ptr<JumpSearch> search;
    bool hasQuery = false;

    void layout() {
        ShowWindow(list, SW_HIDE);
        auto r = bounds(list, window);
        if (!nativeSource) {
            // Give the server filter its own row above the original Cancel button.
            const int gap = MulDiv(3, windowDpi(window), 96);
            const RECT cancel = bounds(GetDlgItem(window, IDCANCEL), window);
            const int height = std::max<int>(cancel.bottom - cancel.top, MulDiv(18, windowDpi(window), 96));
            SetWindowPos(source, HWND_TOP, r.left, r.bottom - height, r.right - r.left, height, SWP_NOACTIVATE);
            r.bottom -= height + gap;
        }
        RECT group = bounds(label, window);
        if (label && group.bottom < r.top) r.top = group.bottom + 1;
        SetWindowPos(results, HWND_TOP, r.left, r.top, r.right - r.left, r.bottom - r.top, SWP_NOACTIVATE);
        ListView_SetColumnWidth(results, 0, listViewportWidth(results));
    }

    void fitResults() const {
        // A modern skin can place several tools in one container. Only resize
        // a frame belonging to Jump to File itself.
        const HWND frame = GetAncestor(window, GA_ROOT);
        if (frame != window && (caption(frame) != caption(window) || IsChild(frame, library) || IsChild(frame, player)))
            return;
        const auto listRect = bounds(results, nullptr);
        const auto headerRect = bounds(ListView_GetHeader(results), nullptr);
        int rowHeight = static_cast<int>(SendMessageW(list, LB_GETITEMHEIGHT, 0, 0));
        rowHeight = std::max(rowHeight, MulDiv(20, windowDpi(results), 96));
        const int rowSpace = listRect.bottom - headerRect.bottom;
        if (rowSpace >= 4 * rowHeight) return;
        const RECT original = bounds(frame, nullptr);
        MONITORINFO monitor{};
        monitor.cbSize = sizeof(monitor);
        if (!GetMonitorInfoW(MonitorFromWindow(frame, MONITOR_DEFAULTTONEAREST), &monitor)) return;
        const RECT& work = monitor.rcWork;
        const LONG height = std::min(original.bottom - original.top + 8 * rowHeight - rowSpace, work.bottom - work.top);
        if (height <= original.bottom - original.top) return;
        const LONG top = std::clamp(original.top, work.top, work.bottom - height);
        SetWindowPos(frame, nullptr, original.left, top, original.right - original.left, height, SWP_NOACTIVATE | SWP_NOZORDER);
    }
    void setStatus(std::wstring value) {
        LVCOLUMNW column{};
        column.mask = LVCF_TEXT;
        column.pszText = value.data();
        ListView_SetColumn(results, 0, &column);
    }
    void enableActions(bool enabled) {
        for (int id : {jumpButton, queueButton, moveButton, IDOK}) {
            if (auto button = GetDlgItem(window, id)) EnableWindow(button, enabled);
        }
    }
    void request(bool refreshIndex = false) {
        rows.clear();
        ListView_SetItemCount(results, 0);
        enableActions(false);
        auto query = caption(edit);
        hasQuery = query.find_first_not_of(L" \t\r\n\f\v") != std::wstring::npos;
        setStatus(hasQuery ? L"Searching..." : L"Type an artist, album or track title");
        search->request(std::move(query), scope, libraryId, refreshIndex);
    }
    void select(int row) {
        if (rows.empty()) return;
        row = std::clamp(row, 0, static_cast<int>(rows.size()) - 1);
        ListView_SetItemState(results, row, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
        ListView_EnsureVisible(results, row, FALSE);
    }
    void receive() {
        std::wstring error;
        if (!search->take(rows, error)) return;
        ListView_SetItemCount(results, static_cast<int>(rows.size()));
        ListView_SetColumnWidth(results, 0, listViewportWidth(results));
        select(0);
        enableActions(!rows.empty());
        if (!error.empty()) setStatus(std::move(error));
        else if (hasQuery) setStatus(std::to_wstring(rows.size()) + (rows.size() == 1 ? L" matching track" : L" matching tracks"));
    }
};
std::unique_ptr<Dialog> dialog;

LRESULT CALLBACK hostProc(HWND, UINT, WPARAM, LPARAM, UINT_PTR, DWORD_PTR);
LRESULT CALLBACK labelProc(HWND hwnd, UINT msg, WPARAM w, LPARAM l, UINT_PTR, DWORD_PTR) {
    if (msg == WM_SETTEXT && dialog) {
        if (hwnd == dialog->source) {
            if (l && reinterpret_cast<const wchar_t*>(l) != dialog->scopeCaption.c_str())
                dialog->nativeModeCaption = reinterpret_cast<const wchar_t*>(l);
            l = reinterpret_cast<LPARAM>(dialog->scopeCaption.c_str());
        } else l = reinterpret_cast<LPARAM>(dialog->searchLabel);
    }
    return DefSubclassProc(hwnd, msg, w, l);
}

// JTFE shows its playlist listbox again whenever the skinned frame resizes.
LRESULT CALLBACK playlistListProc(HWND hwnd, UINT msg, WPARAM w, LPARAM l, UINT_PTR, DWORD_PTR) {
    if ((msg == WM_SHOWWINDOW && w) || (msg == WM_WINDOWPOSCHANGED && IsWindowVisible(hwnd)))
        PostMessageW(GetParent(hwnd), readyMessage, 1, 0);
    return DefSubclassProc(hwnd, msg, w, l);
}

void releaseDialog(bool restore) {
    auto old = std::move(dialog);
    if (!old) return;
    RemoveWindowSubclass(old->window, hostProc, jumpSubclass);
    RemoveWindowSubclass(old->list, playlistListProc, jumpSubclass);
    if (old->label) {
        RemoveWindowSubclass(old->label, labelProc, jumpSubclass);
        SetWindowTextW(old->label, old->nativeSearchLabel.c_str());
    }
    if (old->nativeSource) {
        RemoveWindowSubclass(old->source, labelProc, jumpSubclass);
        SetWindowTextW(old->source, old->nativeModeCaption.c_str());
    } else if (old->source) DestroyWindow(old->source);
    if (old->results) DestroyWindow(old->results);
    if (!old->nativeTitle.empty()) old->setTitle(old->nativeTitle.c_str());
    if (!old->nativeJumpCaption.empty()) SetDlgItemTextW(old->window, jumpButton, old->nativeJumpCaption.c_str());
    if (!restore) return;
    ShowWindow(old->list, SW_SHOWNA);
    old->enableActions(true);
    // Ask the native dialog to rebuild its own rows and count for this text.
    const auto query = caption(old->edit);
    SetWindowTextW(old->edit, L"");
    SetWindowTextW(old->edit, query.c_str());
    InvalidateRect(old->window, nullptr, TRUE);
}

void chooseSource(HWND hwnd) {
    auto& view = *dialog;
    HMENU menu = CreatePopupMenu();
    if (!menu) return;
    auto add = [&](UINT id, std::wstring name, bool checked) {
        for (size_t i = 0; (i = name.find(L'&', i)) != name.npos; i += 2) name.insert(i, 1, L'&');
        AppendMenuW(menu, MF_STRING | (checked ? MF_CHECKED : MF_UNCHECKED), id, name.c_str());
    };
    add(1, L"All servers", !view.scope);
    UINT choice = 2;
    const auto scopes = view.scopes;
    for (const auto& scope : scopes)
        add(choice++, scope.menuLabel(), view.scope == scope.server && view.libraryId == scope.library);
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    const UINT playlist = choice;
    add(choice++, L"Current playlist", false);
    if (view.nativeSource) add(choice, L"Queue manager", false);
    const RECT anchor = bounds(view.source, nullptr);
    MLSKINNEDPOPUP popup{};
    popup.cbSize = sizeof(popup);
    popup.hmenu = menu;
    popup.hwnd = hwnd;
    popup.fuFlags = TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON;
    popup.x = anchor.left;
    popup.y = anchor.bottom;
    popup.skinStyle = SMS_USESKINFONT;
    const UINT selected = hostLibrary->popup(popup);
    DestroyMenu(menu);
    if (!selected || !dialog || dialog->window != hwnd) return;
    HWND edit = view.edit;
    if (selected >= playlist) {
        releaseDialog(true);
        if (selected > playlist) SendDlgItemMessageW(hwnd, queueMode, BM_CLICK, 0, 0);
    } else {
        const auto wanted = selected == 1 ? SearchScope{0, {}, "All servers"} : scopes.at(selected-2);
        if (wanted.server && std::none_of(view.scopes.begin(), view.scopes.end(), [&](const auto& scope) {
            return scope.server == wanted.server && scope.library == wanted.library;
        })) return;
        view.scope = wanted.server;
        view.libraryId = wanted.library;
        view.scopeCaption = L"Search: " + wide(wanted.label) + L"...";
        SetWindowTextW(view.source, view.scopeCaption.c_str());
        view.request();
    }
    SetFocus(edit);
}

void invokeNative(HWND hwnd, WPARAM command, LPARAM sender) {
    auto& view = *dialog;
    const int row = ListView_GetNextItem(view.results, -1, LVNI_SELECTED);
    if (row < 0 || static_cast<size_t>(row) >= view.rows.size()) return;
    const auto match = view.rows[row];
    const int position = locateTrack(match.key);
    if (!dialog || dialog->window != hwnd) return;
    if (!GetDlgItem(hwnd, jumpButton) && !GetDlgItem(hwnd, queueButton)) {
        // Classic Winamp has no action buttons and keeps its own filtered index.
        SendMessageW(player, WM_WA_IPC, position, IPC_SETPLAYLISTPOS);
        SendMessageW(player, WM_COMMAND, 40045, 0); // WINAMP_BUTTON2
        PostMessageW(hwnd, WM_COMMAND, IDCANCEL, 0);
        return;
    }
    // JTFE stores a playlist position in each result and implements the
    // configured jump, queue and move actions against its selected result.
    HWND list = view.list;
    const auto style = GetWindowLongPtrW(list, GWL_STYLE);
    const auto item = SendMessageW(list, LB_ADDSTRING, 0,
        (style & LBS_HASSTRINGS) || !(style & (LBS_OWNERDRAWFIXED | LBS_OWNERDRAWVARIABLE)) ?
        reinterpret_cast<LPARAM>(match.title.c_str()) : position);
    if (item < 0) throw Error("Jump To Song could not select the track.");
    SendMessageW(list, LB_SETITEMDATA, item, position);
    if (style & (LBS_MULTIPLESEL | LBS_EXTENDEDSEL)) {
        SendMessageW(list, LB_SETSEL, FALSE, -1);
        SendMessageW(list, LB_SETSEL, TRUE, item);
        SendMessageW(list, LB_SETCARETINDEX, item, FALSE);
    } else SendMessageW(list, LB_SETCURSEL, item, 0);
    view.invoking = true;
    SendMessageW(hwnd, WM_COMMAND, command, sender);
    if (dialog && dialog->window == hwnd) {
        dialog->invoking = false;
        if (SendMessageW(list, LB_GETITEMDATA, item, 0) == position)
            SendMessageW(list, LB_DELETESTRING, item, 0);
    }
}

LRESULT CALLBACK hostProc(HWND hwnd, UINT msg, WPARAM w, LPARAM l, UINT_PTR, DWORD_PTR) {
    if (!dialog || dialog->window != hwnd) return DefSubclassProc(hwnd, msg, w, l);
    try {
        auto& view = *dialog;
        if (msg == WM_DESTROY || (msg == WM_SHOWWINDOW && !w)) releaseDialog(msg != WM_DESTROY);
        else if (msg == WM_SIZE) {
            auto result = DefSubclassProc(hwnd, msg, w, l);
            if (dialog && dialog->window == hwnd) {
                dialog->layout();
                PostMessageW(hwnd, readyMessage, 1, 0);
            }
            return result;
        } else if (msg == readyMessage) {
            if (w) ShowWindow(view.list, SW_HIDE);
            else view.receive();
            return 0;
        }
        else if (msg == WM_NOTIFY && reinterpret_cast<NMHDR*>(l)->hwndFrom == view.results) {
            auto* info = reinterpret_cast<NMLVDISPINFOW*>(l);
            if (info->hdr.code == NM_CUSTOMDRAW) {
                auto& draw = reinterpret_cast<NMLVCUSTOMDRAW*>(l)->nmcd;
                if (draw.dwDrawStage == CDDS_PREPAINT) return CDRF_NOTIFYITEMDRAW;
                if (draw.dwDrawStage == CDDS_ITEMPREPAINT && draw.dwItemSpec < view.rows.size()) {
                    const int index = static_cast<int>(draw.dwItemSpec);
                    const bool selected = ListView_GetItemState(view.results, index, LVIS_SELECTED) != 0;
                    SetTextColor(draw.hdc, selected ? view.color(WADLG_SELBAR_FGCOLOR, COLOR_HIGHLIGHTTEXT) :
                                                      view.color(WADLG_ITEMFG, COLOR_WINDOWTEXT));
                    SetBkColor(draw.hdc, selected ? view.color(WADLG_SELBAR_BGCOLOR, COLOR_HIGHLIGHT) :
                                                    view.color(WADLG_ITEMBG, COLOR_WINDOW));
                    RECT row = draw.rc;
                    ExtTextOutW(draw.hdc, 0, 0, ETO_OPAQUE, &row, nullptr, 0, nullptr);
                    row.left += 2;
                    DrawTextW(draw.hdc, view.rows[index].title.c_str(), -1, &row,
                              DT_LEFT | DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX | DT_END_ELLIPSIS);
                    if (selected && GetFocus() == view.results) DrawFocusRect(draw.hdc, &draw.rc);
                    return CDRF_SKIPDEFAULT;
                }
            } else if (info->hdr.code == LVN_GETDISPINFOW && info->item.mask & LVIF_TEXT) {
                const int i = info->item.iItem;
                if (i >= 0 && static_cast<size_t>(i) < view.rows.size())
                    lstrcpynW(info->item.pszText, view.rows[i].title.c_str(), info->item.cchTextMax);
            } else if (info->hdr.code == NM_DBLCLK)
                invokeNative(hwnd, MAKEWPARAM(nativeList, LBN_DBLCLK), reinterpret_cast<LPARAM>(view.list));
            return 0;
        } else if (msg == WM_COMMAND && !view.invoking && view.search) {
            const int id = LOWORD(w);
            if ((id == sourceId || id == queueMode) && HIWORD(w) == BN_CLICKED) {
                chooseSource(hwnd);
                return 0;
            }
            if (id == nativeQuery && HIWORD(w) == EN_CHANGE) { view.request(); return 0; }
            if (id == jumpButton || id == queueButton || id == moveButton || id == IDOK ||
                (id == nativeList && HIWORD(w) == LBN_DBLCLK)) {
                invokeNative(hwnd, w, l);
                return 0;
            }
            if (id == IDCANCEL) releaseDialog(true);
        }
    } catch (const std::exception& e) {
        if (dialog) dialog->setStatus(wide(e.what()));
        return 0;
    }
    return DefSubclassProc(hwnd, msg, w, l);
}

BOOL CALLBACK findDialog(HWND hwnd, LPARAM output) {
    if (classIs(hwnd, L"#32770") && IsWindowVisible(hwnd) &&
        classIs(GetDlgItem(hwnd, nativeQuery), L"Edit") && classIs(GetDlgItem(hwnd, nativeList), L"ListBox")) {
        *reinterpret_cast<HWND*>(output) = hwnd;
        return FALSE;
    }
    return TRUE;
}
BOOL CALLBACK findFrame(HWND hwnd, LPARAM output) {
    if (!findDialog(hwnd, output)) return FALSE;
    EnumChildWindows(hwnd, findDialog, output);
    return !*reinterpret_cast<HWND*>(output);
}
HWND visibleDialog() {
    HWND found = nullptr;
    EnumThreadWindows(GetCurrentThreadId(), findFrame, reinterpret_cast<LPARAM>(&found));
    return found;
}
void focusQuery(HWND hwnd) {
    SetActiveWindow(GetAncestor(hwnd, GA_ROOT));
    HWND edit = GetDlgItem(hwnd, nativeQuery);
    SetFocus(edit);
    SendMessageW(edit, EM_SETSEL, 0, -1);
}

void bindDialog(HWND hwnd) {
    if (dialog) releaseDialog(true);
    auto servers = catalog->servers();
    if (servers.empty()) {
        focusQuery(hwnd);
        return;
    }
    dialog = std::make_unique<Dialog>();
    auto& view = *dialog;
    view.window = hwnd;
    view.edit = GetDlgItem(hwnd, nativeQuery);
    view.list = GetDlgItem(hwnd, nativeList);
    view.label = GetDlgItem(hwnd, -1);
    if (!view.label) view.label = GetDlgItem(hwnd, 0xffff);
    view.scopes = searchScopes(servers);
    view.source = GetDlgItem(hwnd, queueMode);
    view.nativeSource = IsWindowVisible(view.source);
    if (view.nativeSource) {
        if (!IsWindowVisible(view.list)) SendMessageW(view.source, BM_CLICK, 0, 0);
        view.nativeModeCaption = caption(view.source);
        SetWindowSubclass(view.source, labelProc, jumpSubclass, 0);
    } else {
        view.source = CreateWindowExW(0, WC_BUTTONW, nullptr, WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
            0,0,0,0, hwnd, reinterpret_cast<HMENU>(sourceId), module, nullptr);
    }
    view.nativeSearchLabel = caption(view.label);
    view.nativeTitle = caption(hwnd);
    const HWND parent = GetAncestor(hwnd, GA_PARENT), frame = GetAncestor(hwnd, GA_ROOT);
    if (classIs(parent, L"Winamp Gen") && caption(parent) == view.nativeTitle) view.embedFrame = parent;
    if (classIs(frame, L"BaseWindow_RootWnd") && caption(frame) == view.nativeTitle &&
        !IsChild(frame, library) && !IsChild(frame, player)) view.skinFrame = frame;
    // Classic can cache the painted frame title. Shared skin containers also keep their own title.
    if (frame != hwnd && !view.skinFrame) view.searchLabel = songSearchTitle;
    SetWindowTextW(view.source, view.scopeCaption.c_str());
    view.results = CreateWindowExW(0, WC_LISTVIEWW, L"Matching tracks", WS_CHILD | WS_VISIBLE | WS_TABSTOP |
        LVS_REPORT | LVS_SINGLESEL | LVS_NOSORTHEADER | LVS_OWNERDATA | LVS_SHOWSELALWAYS,
        0,0,0,0, hwnd, reinterpret_cast<HMENU>(resultsId), module, nullptr);
    if (!view.source || !view.results || !SetWindowSubclass(hwnd, hostProc, jumpSubclass, 0))
        throw Error("Could not attach server search to Jump to File.");
    if (view.label) {
        SetWindowSubclass(view.label, labelProc, jumpSubclass, 0);
        SetWindowTextW(view.label, view.searchLabel);
    }
    const auto font = SendMessageW(view.edit, WM_GETFONT, 0, 0);
    SendMessageW(view.results, WM_SETFONT, font, FALSE);
    if (!view.nativeSource) SendMessageW(view.source, WM_SETFONT, font, FALSE);
    ListView_SetExtendedListViewStyle(view.results, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER);
    ListView_SetBkColor(view.results, view.color(WADLG_ITEMBG, COLOR_WINDOW));
    LVCOLUMNW column{};
    wchar_t heading[] = L"Matching tracks";
    column.mask = LVCF_WIDTH | LVCF_TEXT | LVCF_FMT;
    column.fmt = LVCFMT_LEFT | LVCFMT_FIXED_WIDTH;
    column.pszText = heading;
    ListView_InsertColumn(view.results, 0, &column);
    if (hostLibrary->nativeControls() &&
        hostLibrary->skin(view.results, SKINNEDWND_TYPE_LISTVIEW, SWLVS_FULLROWSELECT | SWLVS_SELALWAYS | SWLVS_DOUBLEBUFFER))
        attachListScrollbars(view.results);
    SetWindowSubclass(view.list, playlistListProc, jumpSubclass, 0);
    view.layout();
    view.fitResults();
    view.setTitle(songSearchTitle);
    if (const HWND jump = GetDlgItem(hwnd, jumpButton)) {
        view.nativeJumpCaption = caption(jump);
        SetWindowTextW(jump, L"&Jump To Song");
    }
    // JTFE can restore its previous playlist query. Keep any new keystrokes
    // the listener entered while the host was opening the native window.
    if (!SendMessageW(view.edit, EM_GETMODIFY, 0, 0) && GetWindowTextLengthW(view.edit))
        SetWindowTextW(view.edit, L"");
    view.search = std::make_unique<JumpSearch>(catalog->databasePath(), hwnd, readyMessage);
    view.request();
    focusQuery(hwnd);
}
void stopDiscovery() {
    if (discoveryTimer) KillTimer(nullptr, discoveryTimer);
    discoveryTimer = 0;
}
void openServerSearch(HWND hwnd) {
    try { bindDialog(hwnd); }
    catch (const std::exception& e) {
        releaseDialog(true);
        MessageBoxW(hwnd, wide(e.what()).c_str(), L"Tangerine Stream", MB_OK | MB_ICONERROR);
    }
}
void discover() {
    HWND hwnd = visibleDialog();
    if (!hwnd && GetTickCount64() < deadline) return;
    stopDiscovery();
    if (hwnd) openServerSearch(hwnd);
}

bool acceptsText(HWND hwnd) {
    wchar_t name[64]{};
    GetClassNameW(hwnd, name, 64);
    return !_wcsicmp(name, L"Edit") || !_wcsnicmp(name, L"RichEdit", 8) ||
        (!_wcsicmp(name, L"ComboBox") && (GetWindowLongPtrW(hwnd, GWL_STYLE) & 3) != CBS_DROPDOWNLIST);
}

bool playerShortcutWindow(HWND hwnd) {
    HWND root = GetAncestor(hwnd, GA_ROOT);
    if (root == GetAncestor(player, GA_ROOT)) return true;
#ifdef IPC_FF_ISMAINWND
    if (classIs(root, L"BaseWindow_RootWnd") &&
        SendMessageW(player, WM_WA_IPC, reinterpret_cast<WPARAM>(root), IPC_FF_ISMAINWND)) return true;
#endif
    HWND playlist = reinterpret_cast<HWND>(SendMessageW(player, WM_WA_IPC, IPC_GETWND_PE, IPC_GETWND));
    return playlist && root == GetAncestor(playlist, GA_ROOT);
}

LRESULT CALLBACK readLibraryKey(int code, WPARAM remove, LPARAM data) {
    if (code == HC_ACTION && remove == PM_REMOVE) {
        auto& msg = *reinterpret_cast<MSG*>(data);
        if (!msg.hwnd && msg.message == WM_TIMER && discoveryTimer && msg.wParam == discoveryTimer) {
            msg.message = WM_NULL;
            discover();
        }
        if (msg.message == WM_KEYDOWN && GetKeyState(VK_CONTROL) >= 0 && GetKeyState(VK_MENU) >= 0 &&
            GetKeyState(VK_SHIFT) >= 0) {
            if (msg.wParam == 'J' && !acceptsText(msg.hwnd) &&
                !(dialog && (dialog->window == msg.hwnd || IsChild(dialog->window, msg.hwnd))) &&
                (msg.hwnd == library || IsChild(library, msg.hwnd))) {
                if (!(msg.lParam & (1L << 30)) && !discoveryTimer) {
                    const HWND open = visibleDialog();
                    if (open && dialog && open == dialog->window) {
                        if (dialog->scope) {
                            dialog->scope = 0;
                            dialog->libraryId.clear();
                            dialog->scopeCaption = L"Search: All servers...";
                            SetWindowTextW(dialog->source, dialog->scopeCaption.c_str());
                            dialog->request();
                        }
                        focusQuery(open);
                    } else if (open) {
                        SetWindowTextW(GetDlgItem(open, nativeQuery), L"");
                        openServerSearch(open);
                    } else {
                        deadline = GetTickCount64() + 2500;
                        discoveryTimer = SetTimer(nullptr, 0, 20, nullptr);
                        PostMessageW(player, WM_COMMAND, jumpCommand, 0);
                    }
                }
                msg.message = WM_NULL;
            } else if (msg.wParam == 'J' && dialog && !acceptsText(msg.hwnd) &&
                       msg.hwnd != dialog->window && !IsChild(dialog->window, msg.hwnd) &&
                       playerShortcutWindow(msg.hwnd)) {
                HWND open = dialog->window;
                releaseDialog(true);
                focusQuery(open);
                msg.message = WM_NULL;
            } else if (dialog && (msg.hwnd == dialog->edit || msg.hwnd == dialog->results)) {
                if (msg.wParam == VK_RETURN) {
                    // Post outside the hook so the host can close a modal dialog normally.
                    const HWND button = GetDlgItem(dialog->window, jumpButton);
                    PostMessageW(dialog->window, WM_COMMAND, button ? jumpButton : IDOK, reinterpret_cast<LPARAM>(button));
                    msg.message = WM_NULL;
                } else if (msg.hwnd == dialog->edit && (msg.wParam == VK_UP || msg.wParam == VK_DOWN)) {
                    const int row = ListView_GetNextItem(dialog->results, -1, LVNI_SELECTED);
                    dialog->select(row + (msg.wParam == VK_UP ? -1 : 1));
                    msg.message = WM_NULL;
                }
            }
        }
    }
    return CallNextHookEx(nullptr, code, remove, data);
}
}

void attachJumpToFile(HWND ml, HWND main, HINSTANCE instance, Store& store,
                      HostLibrary& host, int (*position)(Id)) {
    library = ml;
    player = main;
    module = instance;
    catalog = &store;
    hostLibrary = &host;
    locateTrack = position;
    readyMessage = RegisterWindowMessageW(L"Tangerine Stream Jump to File results");
    keyboardHook = SetWindowsHookExW(WH_GETMESSAGE, readLibraryKey, nullptr, GetWindowThreadProcessId(ml, nullptr));
    if (!keyboardHook) throw Error("Could not attach the Media Library Jump To Song shortcut.");
}

void refreshJumpSources() {
    if (!dialog || !dialog->search) return;
    auto& view = *dialog;
    view.scopes = searchScopes(catalog->servers());
    auto selected = std::find_if(view.scopes.begin(), view.scopes.end(), [&](const auto& scope) {
        return scope.server == view.scope && scope.library == view.libraryId;
    });
    if (selected == view.scopes.end()) {
        view.libraryId.clear();
        selected = std::find_if(view.scopes.begin(), view.scopes.end(),
            [&](const auto& scope) { return scope.server == view.scope && scope.library.empty(); });
    }
    if (selected == view.scopes.end()) view.scope = 0;
    view.scopeCaption = L"Search: " + (view.scope ? wide(selected->label) : std::wstring(L"All servers")) + L"...";
    SetWindowTextW(view.source, view.scopeCaption.c_str());
    view.request(true);
}

void refreshJumpCatalog(CatalogSync& sync) {
    if (!dialog || !dialog->search) return;
    bool changed = false;
    for (const auto& scope : dialog->scopes) {
        if (!scope.library.empty()) continue;
        const auto revision = sync.state(scope.server, {BrowseKind::tracks, {}, {}}).revision;
        if (std::exchange(dialog->trackRevisions[scope.server], revision) != revision) changed = true;
    }
    if (changed) dialog->request(true);
}

void detachJumpToFile() {
    if (keyboardHook) UnhookWindowsHookEx(keyboardHook);
    keyboardHook = nullptr;
    stopDiscovery();
    releaseDialog(true);
    catalog = nullptr;
}
}
