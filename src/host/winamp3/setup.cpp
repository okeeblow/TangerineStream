#include "setup.hpp"
#include "profiles.hpp"
#include "resources.h"
#include "studio/api.h"
#include "bfc/rootwnd.h"

#include <algorithm>
#include <commctrl.h>

namespace tangerine::winamp3 {
namespace {
constexpr UINT closeForm = WM_APP + 1;
constexpr char setupGroup[] = "tangerine.stream.setup";
ComponentAPI* host = nullptr;
Profiles* profiles = nullptr;
void (*profilesChanged)() = nullptr;
HWND form = nullptr;
std::vector<Server> servers;
Id selected = 0;
COLORREF surface, textColor, field, fieldText, buttonFace, selection, selectedText;
HBRUSH surfaceBrush = nullptr, fieldBrush = nullptr;

COLORREF skinColor(const char* name, const char* defaultGroup) {
    const bool communityPlayer = host->main_getBuildNumber() >= 499;
    std::string element = name;
    if (communityPlayer && element.compare(0, 7, "studio.") == 0) element.replace(0, 7, "wasabi.");
    name = element.c_str();
    const char* group = nullptr;
    const char** groupOutput = &group;
    void* args[] = {&name, &groupOutput};
    COLORREF color = 0;
    host->_dispatch(ComponentAPI::SKIN_GETELEMENTCOLOR, &color, args, 2);
    if (!group) group = defaultGroup;
    if (!communityPlayer) return host->filterSkinColor(color, group) & 0xffffff;
    // 499g added the element ID before the gamma-group parameter.
    void* filter[] = {&color, &name, &group};
    COLORREF filtered = color;
    host->_dispatch(ComponentAPI::FILTERSKINCOLOR, &filtered, filter, 3);
    return filtered & 0xffffff;
}

void setStatus(const wchar_t* message) { SetDlgItemTextW(form, IDC_STATUS, message); }

void display(const Server& server) {
    selected = server.id;
    SetDlgItemTextW(form, IDC_NAME, wide(server.name).c_str());
    SetDlgItemTextW(form, IDC_ADDRESS, wide(server.url).c_str());
    SetDlgItemTextW(form, IDC_USERNAME, wide(server.user).c_str());
    SetDlgItemTextW(form, IDC_PASSWORD, L"");
    CheckDlgButton(form, IDC_ENABLED, !selected || profiles->enabled(selected) ? BST_CHECKED : BST_UNCHECKED);
    EnableWindow(GetDlgItem(form, IDC_REMOVE), selected != 0);
    setStatus(selected ? L"Leave the password blank to keep it." : L"");
}

void loadList(Id preferred) {
    servers = profiles->list();
    auto list = GetDlgItem(form, IDC_SERVERS);
    SendMessageW(list, LB_RESETCONTENT, 0, 0);
    int row = 0;
    for (size_t i = 0; i < servers.size(); ++i) {
        SendMessageW(list, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(wide(servers[i].name).c_str()));
        if (servers[i].id == preferred) row = static_cast<int>(i);
    }
    SendMessageW(list, LB_SETCURSEL, servers.empty() ? -1 : row, 0);
    display(servers.empty() ? Server{} : servers[row]);
}

std::string fieldValue(int id) {
    auto edit = GetDlgItem(form, id);
    std::wstring value(GetWindowTextLengthW(edit) + 1, L'\0');
    value.resize(GetWindowTextW(edit, value.data(), static_cast<int>(value.size())));
    return utf8(value);
}

void layout(int width, int height) {
    RECT units{0, 0, 4, 8};
    MapDialogRect(form, &units);
    const auto x = [units](int px) { return MulDiv(px, units.right, 6); };
    const auto y = [units](int px) { return MulDiv(px, units.bottom, 13); };
    const int margin = x(9), spacing = x(5), leftWidth = std::max(x(106), (width - margin * 2) * 3 / 10);
    const int labelX = margin + leftWidth + x(14), editX = labelX + x(68);
    const int editWidth = std::max(x(70), width - margin - editX);
    const int top = y(9), line = std::max(y(19), GetSystemMetrics(SM_CYVSCROLL) + 2);
    const int bottom = height - y(9), buttonHeight = y(22), buttonWidth = x(61);
    auto place = [](int id, int left, int at, int w, int h) {
        MoveWindow(GetDlgItem(form, id), left, at, w, std::max(1, h), TRUE);
    };
    place(IDC_SERVERS_LABEL, margin, top, leftWidth, y(14));
    const int listTop = top + y(16), listBottom = bottom - buttonHeight - y(6);
    place(IDC_SERVERS, margin, listTop, leftWidth, listBottom - listTop);
    const int addWidth = (leftWidth - spacing) / 2;
    place(IDC_ADD, margin, bottom - buttonHeight, addWidth, buttonHeight);
    place(IDC_REMOVE, margin + addWidth + spacing, bottom - buttonHeight, leftWidth - addWidth - spacing, buttonHeight);
    const int edits[] = {IDC_NAME, IDC_ADDRESS, IDC_USERNAME, IDC_PASSWORD};
    const int labels[] = {IDC_NAME_LABEL, IDC_ADDRESS_LABEL, IDC_USERNAME_LABEL, IDC_PASSWORD_LABEL};
    const int rowStep = std::min(y(31), std::max(line + 2, (height - top - buttonHeight - y(37)) / 4));
    for (int i = 0; i < 4; ++i) {
        const int row = top + i * rowStep;
        place(labels[i], labelX, row + y(3), editX - labelX - 2, line);
        place(edits[i], editX, row, editWidth, line);
    }
    const int enabledTop = top + 3 * rowStep + line + y(4);
    place(IDC_ENABLED, editX, enabledTop, editWidth, line);
    const int messageTop = enabledTop + line + y(3);
    place(IDC_STATUS, labelX, messageTop, width - labelX - margin, bottom - buttonHeight - messageTop);
    place(IDOK, width - margin - 2 * buttonWidth - spacing, bottom - buttonHeight, buttonWidth, buttonHeight);
    place(IDCANCEL, width - margin - buttonWidth, bottom - buttonHeight, buttonWidth, buttonHeight);
}

void drawButton(const DRAWITEMSTRUCT& item) {
    RECT rect = item.rcItem;
    const bool pressed = (item.itemState & ODS_SELECTED) != 0;
    SetDCBrushColor(item.hDC, buttonFace);
    FillRect(item.hDC, &rect, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
    DrawEdge(item.hDC, &rect, pressed ? BDR_SUNKENOUTER : BDR_RAISEDINNER, BF_RECT | BF_ADJUST);
    if (pressed) OffsetRect(&rect, 1, 1);
    wchar_t text[32]{};
    GetWindowTextW(item.hwndItem, text, 32);
    SetBkMode(item.hDC, TRANSPARENT);
    SetTextColor(item.hDC, (item.itemState & ODS_DISABLED) ? GetSysColor(COLOR_GRAYTEXT) : textColor);
    DrawTextW(item.hDC, text, -1, &rect, DT_CENTER | DT_SINGLELINE | DT_VCENTER |
              ((item.itemState & ODS_NOACCEL) ? DT_HIDEPREFIX : 0));
    if (item.itemState & ODS_FOCUS) { InflateRect(&rect, -2, -2); DrawFocusRect(item.hDC, &rect); }
}

void drawServer(const DRAWITEMSTRUCT& item) {
    const bool picked = (item.itemState & ODS_SELECTED) != 0;
    SetDCBrushColor(item.hDC, picked ? selection : field);
    RECT bounds = item.rcItem;
    FillRect(item.hDC, &bounds, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
    if (item.itemID < servers.size()) {
        bounds.left += 3;
        SetBkMode(item.hDC, TRANSPARENT);
        SetTextColor(item.hDC, picked ? selectedText : fieldText);
        DrawTextW(item.hDC, wide(servers[item.itemID].name).c_str(), -1, &bounds,
                  DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
    }
    if (item.itemState & ODS_FOCUS) DrawFocusRect(item.hDC, &item.rcItem);
}

LRESULT CALLBACK fieldKeys(HWND control, UINT message, WPARAM key, LPARAM data, UINT_PTR, DWORD_PTR) {
    if (message == WM_KEYDOWN) {
        if (key == VK_TAB) {
            SetFocus(GetNextDlgTabItem(form, control, GetKeyState(VK_SHIFT) < 0));
            return 0;
        }
        if (key == VK_ESCAPE) { PostMessageW(form, closeForm, 0, 0); return 0; }
        if (key == VK_RETURN) {
            const int id = GetDlgCtrlID(control);
            const bool button = id == IDOK || id == IDCANCEL || id == IDC_ADD || id == IDC_REMOVE;
            PostMessageW(form, WM_COMMAND, button ? id : IDOK, 0);
            return 0;
        }
    }
    return DefSubclassProc(control, message, key, data);
}

INT_PTR CALLBACK setupProc(HWND window, UINT message, WPARAM w, LPARAM l) {
    try {
        switch (message) {
        case WM_INITDIALOG: {
            form = window;
            for (auto child = GetWindow(form, GW_CHILD); child; child = GetWindow(child, GW_HWNDNEXT))
                SetWindowSubclass(child, fieldKeys, 1, 0);
            loadList(0);
            SetFocus(GetDlgItem(form, selected ? IDC_SERVERS : IDC_NAME));
            return FALSE;
        }
        case WM_SIZE: layout(LOWORD(l), HIWORD(l)); return TRUE;
        case WM_CTLCOLORDLG: return reinterpret_cast<INT_PTR>(surfaceBrush);
        case WM_CTLCOLORSTATIC:
        case WM_CTLCOLOREDIT:
        case WM_CTLCOLORLISTBOX: {
            const bool editable = message != WM_CTLCOLORSTATIC;
            auto dc = reinterpret_cast<HDC>(w);
            SetTextColor(dc, editable ? fieldText : textColor);
            SetBkColor(dc, editable ? field : surface);
            return reinterpret_cast<INT_PTR>(editable ? fieldBrush : surfaceBrush);
        }
        case WM_MEASUREITEM: {
            auto& item = *reinterpret_cast<MEASUREITEMSTRUCT*>(l);
            if (item.CtlID != IDC_SERVERS) return FALSE;
            RECT line{0, 0, 0, 10};
            MapDialogRect(window, &line);
            item.itemHeight = line.bottom;
            return TRUE;
        }
        case WM_DRAWITEM: {
            const auto& item = *reinterpret_cast<DRAWITEMSTRUCT*>(l);
            if (item.CtlID == IDC_SERVERS) drawServer(item);
            else drawButton(item);
            return TRUE;
        }
        case WM_NCDESTROY:
            form = nullptr;
            servers.clear();
            DeleteObject(surfaceBrush); DeleteObject(fieldBrush);
            surfaceBrush = fieldBrush = nullptr;
            return FALSE;
        case closeForm: closeServerSetup(); return TRUE;
        case WM_COMMAND:
            switch (LOWORD(w)) {
            case IDC_SERVERS:
                if (HIWORD(w) == LBN_SELCHANGE) {
                    auto row = SendDlgItemMessageW(form, IDC_SERVERS, LB_GETCURSEL, 0, 0);
                    if (row >= 0 && static_cast<size_t>(row) < servers.size()) display(servers[row]);
                }
                break;
            case IDC_ADD:
                SendDlgItemMessageW(form, IDC_SERVERS, LB_SETCURSEL, -1, 0);
                display({});
                SetFocus(GetDlgItem(form, IDC_NAME));
                break;
            case IDC_REMOVE:
                if (selected) {
                    profiles->remove(selected);
                    loadList(0);
                    profilesChanged();
                }
                break;
            case IDOK: {
                Server server;
                server.id = selected;
                server.name = fieldValue(IDC_NAME);
                server.url = fieldValue(IDC_ADDRESS);
                server.user = fieldValue(IDC_USERNAME);
                server.password = fieldValue(IDC_PASSWORD);
                loadList(profiles->save(std::move(server), IsDlgButtonChecked(form, IDC_ENABLED) == BST_CHECKED));
                profilesChanged();
                setStatus(L"Server saved.");
                break;
            }
            case IDCANCEL: PostMessageW(form, closeForm, 0, 0); break;
            default: return FALSE;
            }
            return TRUE;
        }
    } catch (const std::exception& error) { setStatus(wide(error.what()).c_str()); return TRUE; }
    return FALSE;
}

RootWnd* setupPanel() {
    if (host->main_getBuildNumber() >= 499) {
        // The 499 SDK's inline enumeration wrapper omits its index.
        const char* group = setupGroup;
        int first = 0, count = 0;
        void* args[] = {&group, &first};
        host->_dispatch(ComponentAPI::SKINWND_GETNUMBYGROUPID, &count, args, 1);
        RootWnd* panel = nullptr;
        if (count) host->_dispatch(ComponentAPI::SKINWND_ENUMBYGROUPID, &panel, args, 2);
        return panel;
    }
    return host->skinwnd_getNumByGuid(setupWindowId) ? host->skinwnd_enumByGuid(setupWindowId, 0) : nullptr;
}

void fitForm() {
    auto* panel = setupPanel();
    if (!panel || !form) return;
    RECT bounds{};
    panel->getWindowRect(&bounds);
    MapWindowPoints(HWND_DESKTOP, GetParent(form), reinterpret_cast<POINT*>(&bounds), 2);
    SetWindowPos(form, HWND_TOP, bounds.left, bounds.top, bounds.right - bounds.left,
                 bounds.bottom - bounds.top, SWP_NOACTIVATE | SWP_SHOWWINDOW);
}

LRESULT CALLBACK panelResize(HWND window, UINT message, WPARAM w, LPARAM l, UINT_PTR, DWORD_PTR) {
    auto result = DefSubclassProc(window, message, w, l);
    if (message == WM_SIZE && form) fitForm();
    return result;
}
}

void openServerSetup(ComponentAPI* api, HINSTANCE module, Profiles& accounts, void (*changed)()) {
    host = api;
    profiles = &accounts;
    profilesChanged = changed;
    auto* panel = setupPanel();
    if (!panel) {
        if (host->main_getBuildNumber() >= 499) host->skinwnd_toggleByGroupId(setupGroup, "resizable_nostatus");
        else host->skinwnd_toggleByGuid(setupWindowId, "resizable_nostatus");
        panel = setupPanel();
    }
    if (!panel) throw Error("The player could not open the server setup window.");
    auto* frame = panel->getDesktopParent();
    if (!frame) frame = panel;
    frame->setVisible(TRUE);
    frame->bringToFront();
    if (!form) {
        RECT current{};
        frame->getWindowRect(&current);
        frame->resize(current.left, current.top, 484, 255);
        surface = skinColor("studio.msgBox.background", "Backgrounds");
        textColor = skinColor("studio.textBar.text", "Text");
        field = skinColor("wasabi.edit.background", "Backgrounds");
        fieldText = skinColor("wasabi.edit.text", "Text");
        selection = skinColor("studio.list.item.selected", "Text Backgrounds");
        selectedText = skinColor("studio.list.item.selected.fg", "Text");
        buttonFace = skinColor("studio.list.column.background", "Text Backgrounds");
        surfaceBrush = CreateSolidBrush(surface);
        fieldBrush = CreateSolidBrush(field);
        auto parent = panel->gethWnd();
        if (!CreateDialogParamW(module, MAKEINTRESOURCEW(IDD_SERVER_SETUP), parent, setupProc, 0))
            throw Error("The player could not create the server controls.");
        SetWindowSubclass(parent, panelResize, 1, 0);
    }
    fitForm();
    SetFocus(GetDlgItem(form, selected ? IDC_SERVERS : IDC_NAME));
}

void closeServerSetup() {
    if (!host) return;
    if (form) {
        RemoveWindowSubclass(GetParent(form), panelResize, 1);
        DestroyWindow(form);
    }
    if (auto* panel = setupPanel()) host->skinwnd_destroy(panel);
    host = nullptr;
    profiles = nullptr;
}
}
