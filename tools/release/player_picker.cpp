// The NSIS player page. Keep a row per installation, including portable copies.
#include <windows.h>
#include <windowsx.h>
#include <commctrl.h>
#include <shlwapi.h>
#include <shellapi.h>
#include <uxtheme.h>
#include <vssym32.h>
#include <algorithm>
#include <filesystem>
#include <string>
#include <vector>
#include "running_players.hpp"
#include "payload_names.hpp"

namespace {
namespace fs = std::filesystem;
enum class Host { winamp, pe, winamp3, wasabi, wacup32, wacup64 };
struct Player {
    fs::path folder;
    Host host;
    bool checked;
};
std::vector<Player> players;
HWND list;

bool begins(const std::wstring& text, const wchar_t* prefix) {
    return StrCmpNIW(text.c_str(), prefix, lstrlenW(prefix)) == 0;
}

std::wstring product_name(const std::vector<BYTE>& info) {
    struct Translation { WORD language, codepage; };
    Translation* translations = nullptr;
    UINT length = 0;
    if (VerQueryValueW(info.data(), L"\\VarFileInfo\\Translation",
            reinterpret_cast<void**>(&translations), &length)) {
        for (UINT i = 0; i < length / sizeof(Translation); ++i) {
            wchar_t key[64];
            swprintf_s(key, L"\\StringFileInfo\\%04x%04x\\ProductName",
                       translations[i].language, translations[i].codepage);
            wchar_t* value = nullptr;
            UINT size = 0;
            if (VerQueryValueW(info.data(), key, reinterpret_cast<void**>(&value), &size) && size)
                return value;
        }
    }
    return {};
}

bool identify(const fs::path& folder, Host& host) {
    DWORD type;
    // WACUP can ship a winamp.exe launcher beside the real player.
    auto wacup = folder / L"wacup.exe";
    if (GetFileAttributesW(wacup.c_str()) != INVALID_FILE_ATTRIBUTES) {
        if (!GetBinaryTypeW(wacup.c_str(), &type) || (type != SCS_32BIT_BINARY && type != SCS_64BIT_BINARY))
            return false;
        host = type == SCS_32BIT_BINARY ? Host::wacup32 : Host::wacup64;
        return true;
    }
    for (auto name : {L"winamp3.exe", L"wasabi.exe", L"winamp.exe"}) {
        auto exe = folder / name;
        if (!GetBinaryTypeW(exe.c_str(), &type) || type != SCS_32BIT_BINARY) continue;
        DWORD ignored;
        std::vector<BYTE> info(GetFileVersionInfoSizeW(exe.c_str(), &ignored));
        if (info.empty() || !GetFileVersionInfoW(exe.c_str(), 0, info.size(), info.data())) continue;
        auto product = product_name(info);
        if (StrCmpIW(name, L"winamp3.exe") == 0) {
            host = Host::winamp3;
        } else if (StrCmpIW(name, L"wasabi.exe") == 0) {
            host = Host::wasabi;
        } else if (begins(product, L"WinampPE") || begins(product, L"Winamp PE")) {
            host = Host::pe;
        } else {
            VS_FIXEDFILEINFO* fixed = nullptr;
            UINT size = 0;
            if (!VerQueryValueW(info.data(), L"\\", reinterpret_cast<void**>(&fixed), &size) ||
                size < sizeof(*fixed) || HIWORD(fixed->dwFileVersionMS) != 2) continue;
            auto minor = LOWORD(fixed->dwFileVersionMS);
            if (minor != 9 && (minor < 90 || minor > 99)) continue;
            host = Host::winamp;
        }
        return true;
    }
    return false;
}

// Return the row index, or -1 if this directory contains no supported player.
int add_folder(fs::path folder) {
    if (!folder.is_absolute()) return -1;
    folder = folder.lexically_normal();
    if (!folder.has_filename()) folder = folder.parent_path();
    Host host;
    if (!identify(folder, host)) return -1;
    for (size_t i = 0; i < players.size(); ++i) {
        if (host == Host::wacup64 && players[i].folder.empty()) players[i].folder = folder;
        if (!StrCmpIW(folder.c_str(), players[i].folder.c_str())) return static_cast<int>(i);
    }
    players.push_back({folder, host, host != Host::wacup64});
    return static_cast<int>(players.size()) - 1;
}

std::wstring value(HKEY key, const wchar_t* subkey, const wchar_t* field, REGSAM view) {
    HKEY child;
    if (RegOpenKeyExW(key, subkey, 0, KEY_QUERY_VALUE | view, &child) != ERROR_SUCCESS) return {};
    wchar_t data[4096];
    DWORD bytes = sizeof(data);
    auto result = RegGetValueW(child, nullptr, field, RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ,
                               nullptr, data, &bytes);
    RegCloseKey(child);
    return result == ERROR_SUCCESS ? data : L"";
}

void inspect_path(std::wstring path) {
    if (path.empty()) return;
    if (path.front() == L'"') path = path.substr(1, path.find(L'"', 1) - 1);
    else if (auto end = StrStrIW(path.c_str(), L".exe")) path.resize(end - path.c_str() + 4);
    fs::path file(path);
    if (!PathIsNetworkPathW(file.c_str()))
        add_folder(StrCmpIW(file.extension().c_str(), L".exe") == 0 ? file.parent_path() : file);
}

void detect_registered(HKEY hive, REGSAM view) {
    HKEY software;
    if (RegOpenKeyExW(hive, L"SOFTWARE", 0, KEY_READ | view, &software) != ERROR_SUCCESS) return;
    for (auto app : {L"Winamp", L"Winamp3", L"WinampPE", L"WACUP", L"Wasabi.Player"})
        inspect_path(value(software, app, nullptr, view));
    // The original Winamp3 and 499g installers also consult this doubled key.
    for (auto app : {L"Winamp3", L"wasabi.player"}) {
        auto key = std::wstring(L"Microsoft\\Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\") + app;
        inspect_path(value(software, key.c_str(), L"UninstallString", view));
    }
    for (auto exe : {L"winamp.exe", L"winamp3.exe", L"wasabi.exe", L"wacup.exe"}) {
        auto key = std::wstring(L"Microsoft\\Windows\\CurrentVersion\\App Paths\\") + exe;
        inspect_path(value(software, key.c_str(), nullptr, view));
    }
    HKEY uninstall;
    if (RegOpenKeyExW(software, L"Microsoft\\Windows\\CurrentVersion\\Uninstall", 0,
                      KEY_READ | view, &uninstall) == ERROR_SUCCESS) {
        for (DWORD i = 0; ; ++i) {
            wchar_t key[256];
            DWORD size = ARRAYSIZE(key);
            if (RegEnumKeyExW(uninstall, i, key, &size, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS) break;
            auto display = value(uninstall, key, L"DisplayName", view);
            for (auto prefix : {L"Winamp", L"WACUP", L"Wasabi", L"Nullsoft Winamp"}) {
                if (!begins(display, prefix) && !begins(key, prefix)) continue;
                for (auto field : {L"InstallLocation", L"DisplayIcon", L"UninstallString"})
                    inspect_path(value(uninstall, key, field, view));
                break;
            }
        }
        RegCloseKey(uninstall);
    }
    RegCloseKey(software);
}

void discover() {
    for (auto hive : {HKEY_CURRENT_USER, HKEY_LOCAL_MACHINE})
        for (auto view : {KEY_WOW64_32KEY, KEY_WOW64_64KEY}) detect_registered(hive, view);
    for (auto env : {L"ProgramFiles", L"ProgramFiles(x86)", L"ProgramW6432", L"LOCALAPPDATA"}) {
        wchar_t base[MAX_PATH];
        DWORD length = GetEnvironmentVariableW(env, base, ARRAYSIZE(base));
        if (!length || length >= ARRAYSIZE(base) || PathIsNetworkPathW(base)) continue;
        fs::path root(base);
        if (!StrCmpIW(env, L"LOCALAPPDATA")) root /= L"Programs";
        for (auto dir : {L"Winamp", L"Winamp PE", L"WinampPE", L"Winamp3", L"Wasabi.Player",
                         L"WasabiPlayer", L"Wasabi", L"WACUP", L"WACUP (x64)", L"WACUP64"})
            add_folder(root / dir);
    }
}

PCWSTR label(Host host) {
    switch (host) {
    case Host::winamp: return L"Winamp 2.9x";
    case Host::pe: return L"Winamp PE";
    case Host::winamp3: return L"Winamp3";
    case Host::wasabi: return L"Wasabi.Player";
    case Host::wacup32: return L"WACUP 32-bit";
    default: return L"WACUP 64-bit";
    }
}

void insert_row(int i) {
    const auto& player = players[i];
    LVITEMW item{};
    item.mask = LVIF_TEXT;
    item.iItem = i;
    item.pszText = const_cast<PWSTR>(label(player.host));
    ListView_InsertItem(list, &item);
    auto folder = player.folder.empty() ? L"Unavailable" : player.folder.c_str();
    ListView_SetItemText(list, i, 1, const_cast<PWSTR>(folder));
    ListView_SetCheckState(list, i, player.checked);
}

HRESULT CALLBACK wacup_link(HWND dialog, UINT message, WPARAM, LPARAM, LONG_PTR) {
    if (message == TDN_HYPERLINK_CLICKED)
        ShellExecuteW(dialog, L"open", L"https://getwacup.com/", nullptr, nullptr, SW_SHOWNORMAL);
    return S_OK;
}

void explain(HWND window) {
    TASKDIALOGCONFIG dialog{};
    dialog.cbSize = sizeof(dialog);
    dialog.hwndParent = GetAncestor(window, GA_ROOT);
    dialog.dwFlags = TDF_ENABLE_HYPERLINKS | TDF_POSITION_RELATIVE_TO_WINDOW;
    dialog.dwCommonButtons = TDCBF_OK_BUTTON;
    dialog.pszWindowTitle = L"WACUP 64-bit plug-in support";
    dialog.pszMainInstruction = L"WACUP 64-bit cannot load third-party plug-ins.";
    dialog.pszContent = L"Tangerine Stream needs 32-bit WACUP. "
        L"Download it from the <a href=\"https://getwacup.com/\">WACUP home page</a>.";
    dialog.pfCallback = wacup_link;
    TaskDialogIndirect(&dialog, nullptr, nullptr, nullptr);
}

bool unavailable_at(HWND view, LPARAM position) {
    LVHITTESTINFO hit{};
    hit.pt = {GET_X_LPARAM(position), GET_Y_LPARAM(position)};
    int row = ListView_SubItemHitTest(view, &hit);
    return row >= 0 && players[row].host == Host::wacup64;
}

TOOLINFOW wacup_tip(HWND view) {
    TOOLINFOW tool{sizeof(tool)};
    tool.hwnd = view;
    tool.uId = 1;
    tool.uFlags = TTF_TRACK | TTF_ABSOLUTE;
    tool.lpszText = const_cast<PWSTR>(L"WACUP 64-bit cannot load third-party plug-ins. Click for 32-bit WACUP.");
    return tool;
}

LRESULT CALLBACK list_proc(HWND view, UINT message, WPARAM wp, LPARAM lp, UINT_PTR id, DWORD_PTR data) {
    HWND tip = reinterpret_cast<HWND>(data);
    switch (message) {
    case WM_MOUSEMOVE:
        if (unavailable_at(view, lp)) {
            TRACKMOUSEEVENT track{sizeof(track), TME_HOVER | TME_LEAVE, view, HOVER_DEFAULT};
            TrackMouseEvent(&track);
            break;
        }
        [[fallthrough]];
    case WM_MOUSELEAVE:
    case WM_MOUSEWHEEL:
    case WM_HSCROLL:
    case WM_VSCROLL:
    case WM_KEYDOWN:
    case WM_LBUTTONDOWN:
    case WM_LBUTTONDBLCLK: {
        if (IsWindowVisible(tip)) {
            auto tool = wacup_tip(view);
            SendMessageW(tip, TTM_TRACKACTIVATE, FALSE, reinterpret_cast<LPARAM>(&tool));
        }
        if ((message == WM_LBUTTONDOWN || message == WM_LBUTTONDBLCLK) && unavailable_at(view, lp)) {
            explain(GetParent(view));
            return 0;
        }
        break;
    }
    case WM_MOUSEHOVER:
        if (unavailable_at(view, lp)) {
            POINT point{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
            ClientToScreen(view, &point);
            SendMessageW(ListView_GetToolTips(view), TTM_POP, 0, 0);
            SendMessageW(tip, TTM_TRACKPOSITION, 0, MAKELPARAM(point.x, point.y + GetSystemMetrics(SM_CYCURSOR) / 2));
            auto tool = wacup_tip(view);
            SendMessageW(tip, TTM_TRACKACTIVATE, TRUE, reinterpret_cast<LPARAM>(&tool));
        }
        break;
    case WM_NCDESTROY:
        RemoveWindowSubclass(view, list_proc, id);
        DestroyWindow(tip);
        break;
    }
    return DefSubclassProc(view, message, wp, lp);
}

LRESULT CALLBACK page_proc(HWND page, UINT message, WPARAM wp, LPARAM lp, UINT_PTR id, DWORD_PTR) {
    if (message == WM_NCDESTROY) RemoveWindowSubclass(page, page_proc, id);
    if (message != WM_NOTIFY) return DefSubclassProc(page, message, wp, lp);
    auto header = reinterpret_cast<NMHDR*>(lp);
    if (header->hwndFrom != list) return DefSubclassProc(page, message, wp, lp);
    auto change = reinterpret_cast<NMLISTVIEW*>(lp);
    if (header->code == LVN_ITEMCHANGING && change->iItem >= 0 &&
        players[change->iItem].host == Host::wacup64 && (change->uChanged & LVIF_STATE) &&
        ((change->uNewState & LVIS_SELECTED) || (change->uNewState & LVIS_STATEIMAGEMASK) > INDEXTOSTATEIMAGEMASK(1)))
        return TRUE;
    if (header->code == NM_RETURN || header->code == LVN_KEYDOWN) {
        int row = ListView_GetNextItem(list, -1, LVNI_FOCUSED);
        bool activate = header->code != LVN_KEYDOWN || reinterpret_cast<NMLVKEYDOWN*>(lp)->wVKey == VK_SPACE;
        if (activate && row >= 0 && players[row].host == Host::wacup64) explain(page);
    }
    if (header->code == NM_CUSTOMDRAW) {
        auto draw = reinterpret_cast<NMLVCUSTOMDRAW*>(lp);
        if (draw->nmcd.dwDrawStage == CDDS_PREPAINT) return CDRF_NOTIFYITEMDRAW;
        auto row = static_cast<int>(draw->nmcd.dwItemSpec);
        if (row >= 0 && row < static_cast<int>(players.size()) && players[row].host == Host::wacup64) {
            if (draw->nmcd.dwDrawStage == CDDS_ITEMPREPAINT) {
                draw->clrText = GetSysColor(COLOR_GRAYTEXT);
                return CDRF_NOTIFYPOSTPAINT;
            }
            if (draw->nmcd.dwDrawStage == CDDS_ITEMPOSTPAINT) {
                RECT box, icon;
                ListView_GetItemRect(list, row, &box, LVIR_BOUNDS);
                ListView_GetItemRect(list, row, &icon, LVIR_ICON);
                box.right = icon.left;
                FillRect(draw->nmcd.hdc, &box, GetSysColorBrush(COLOR_WINDOW));
                int w, h;
                ImageList_GetIconSize(ListView_GetImageList(list, LVSIL_STATE), &w, &h);
                box.left += (box.right - box.left - w) / 2;
                box.top += (box.bottom - box.top - h) / 2;
                box.bottom = box.top + h;
                box.right = box.left + w;
                HTHEME theme = OpenThemeData(list, L"Button");
                if (theme) {
                    DrawThemeBackground(theme, draw->nmcd.hdc, BP_CHECKBOX, CBS_UNCHECKEDDISABLED, &box, nullptr);
                    CloseThemeData(theme);
                } else DrawFrameControl(draw->nmcd.hdc, &box, DFC_BUTTON, DFCS_BUTTONCHECK | DFCS_INACTIVE);
            }
        }
    }
    return DefSubclassProc(page, message, wp, lp);
}
}

extern "C" __declspec(dllexport) void WINAPI BindPlayers(HWND control) {
    list = control;
    if (players.empty()) {
        discover();
        if (std::none_of(players.begin(), players.end(), [](const Player& p){ return p.host == Host::wacup64; }))
            players.push_back({{}, Host::wacup64, false});
    }
    ListView_SetExtendedListViewStyle(list, LVS_EX_CHECKBOXES | LVS_EX_FULLROWSELECT | LVS_EX_LABELTIP);
    RECT bounds;
    GetClientRect(list, &bounds);
    int width = ListView_GetStringWidth(list, L"  WACUP 64-bit      ") + GetSystemMetrics(SM_CXMENUCHECK);
    LVCOLUMNW column{};
    column.mask = LVCF_TEXT | LVCF_WIDTH;
    column.pszText = const_cast<PWSTR>(L"Player");
    column.cx = width;
    ListView_InsertColumn(list, 0, &column);
    column.pszText = const_cast<PWSTR>(L"Folder");
    column.cx = std::max(40L, bounds.right - width - GetSystemMetrics(SM_CXVSCROLL));
    ListView_InsertColumn(list, 1, &column);
    SetWindowSubclass(GetParent(list), page_proc, 1, 0);
    HWND tip = CreateWindowExW(WS_EX_TOPMOST | WS_EX_NOACTIVATE, TOOLTIPS_CLASSW, nullptr,
        WS_POPUP | TTS_ALWAYSTIP | TTS_NOPREFIX, 0, 0, 0, 0, list, nullptr, GetModuleHandleW(nullptr), nullptr);
    auto tool = wacup_tip(list);
    SendMessageW(tip, TTM_ADDTOOLW, 0, reinterpret_cast<LPARAM>(&tool));
    SendMessageW(tip, TTM_SETMAXTIPWIDTH, 0, bounds.right);
    SetWindowSubclass(list, list_proc, 1, reinterpret_cast<DWORD_PTR>(tip));
    for (size_t i = 0; i < players.size(); ++i) insert_row(i);
}

extern "C" __declspec(dllexport) int WINAPI AddPlayer(PCWSTR folder) {
    int previous = static_cast<int>(players.size());
    int row = add_folder(folder);
    if (row < 0) return 0;
    if (row == previous) insert_row(row);
    else ListView_SetItemText(list, row, 1, const_cast<PWSTR>(players[row].folder.c_str()));
    ListView_EnsureVisible(list, row, FALSE);
    if (players[row].host != Host::wacup64) ListView_SetCheckState(list, row, true);
    return 1;
}

extern "C" __declspec(dllexport) int WINAPI SavePlayerSelection() {
    int count = 0;
    for (size_t i = 0; i < players.size(); ++i) {
        auto& player = players[i];
        player.checked = player.host != Host::wacup64 && ListView_GetCheckState(list, i) == TRUE;
        if (player.checked) ++count;
    }
    return count;
}

extern "C" __declspec(dllexport) BOOL WINAPI PlayersReady(HWND owner) {
    std::vector<PlayerUpdate> targets;
    for (const auto& p : players) {
        if (!p.checked || p.host == Host::wacup64) continue;
        PlayerUpdate update{label(p.host), p.folder, {}, {}};
        if (p.host == Host::winamp3 || p.host == Host::wasabi) {
            update.executable_names.push_back(p.host == Host::winamp3 ? L"winamp3.exe" : L"wasabi.exe");
            auto components = p.folder / L"Wacs";
            if (p.host == Host::wasabi) components /= L"tangerine.stream";
            update.destination_files.push_back(components / component_name);
        } else {
            update.executable_names.push_back(L"winamp.exe");
            if (p.host == Host::wacup32) update.executable_names.push_back(L"wacup.exe");
            for (auto name : plugin_names) update.destination_files.push_back(p.folder / L"Plugins" / name);
        }
        update.destination_files.push_back(p.folder / L"Tangerine Stream README.txt");
        targets.push_back(std::move(update));
    }
    return players_ready_to_update(owner, targets);
}

// Return stable strings to NSIS while the DLL is loaded. Recheck the player
// immediately before installing in case its directory has since changed.
extern "C" __declspec(dllexport) PCWSTR WINAPI NextFolder(int* cursor, int* layout) {
    while (*cursor < static_cast<int>(players.size())) {
        const auto& p = players[(*cursor)++];
        if (!p.checked || p.host == Host::wacup64) continue;
        Host current;
        *layout = !identify(p.folder, current) || current != p.host ? -1 :
                  p.host == Host::winamp3 ? 1 : p.host == Host::wasabi ? 2 : 0;
        return p.folder.c_str();
    }
    return L"";
}
