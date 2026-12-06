#include "ui/list_scroll.hpp"
#include "ui/dpi.hpp"
#include "host/ml_sdk.hpp"
#include "tangerine_product.h"

#include <algorithm>
#include <climits>
#include <commctrl.h>
#include <cstdlib>
#include <memory>
#include <optional>

namespace tangerine {
namespace {

struct ListScroll {
    HWND list;
    int wheelRemainder = 0;
    int rowRemainder = 0;
    bool touchPanning = false;
    bool albumRows = false;
    int pressedRow = -1;
    POINT pressPoint{};
    std::optional<int> lastPanY;
    GESTURECONFIG previousPan{GID_PAN, 0, 0};
    bool pending = false;
    bool horizontalEnabled = true;
    UINT sync = RegisterWindowMessageW(TS_PRODUCT_NAME_W L".SyncListScrollbars");
    UINT directWheel = RegisterWindowMessageW(L"WINAMP_WM_DIRECT_MOUSE_WHEEL");

    void schedule() {
        if (!pending) pending = PostMessageW(list, sync, 0, 0) != FALSE;
    }

    void fitHorizontalBar() {
        const int viewport = listViewportWidth(list);
        if (!viewport) return;
        int width = 0;
        if ((GetWindowLongPtrW(list, GWL_STYLE) & LVS_TYPEMASK) == LVS_ICON) {
            RECT extent{};
            if (!ListView_GetViewRect(list, &extent)) return;
            width = extent.right + GetScrollPos(list, SB_HORZ);
        } else {
            const int columns = Header_GetItemCount(ListView_GetHeader(list));
            for (int i = 0; i < columns; ++i) width += ListView_GetColumnWidth(list, i);
        }
        const bool show = width > viewport;
        if (show != horizontalEnabled) {
            horizontalEnabled = show;
            MLSkinnedScrollWnd_ShowHorzBar(list, show);
        }
    }

    void wheel(int delta) {
        UINT lines = 3;
        SystemParametersInfoW(SPI_GETWHEELSCROLLLINES, 0, &lines, 0);
        if (!lines) return;

        RECT client{};
        GetClientRect(list, &client);
        RECT item{};
        if (!ListView_GetItemRect(list, 0, &item, LVIR_BOUNDS)) return;
        const bool report = (GetWindowLongPtrW(list, GWL_STYLE) & LVS_TYPEMASK) == LVS_REPORT;
        const int lineHeight = report ? std::max(1L, item.bottom - item.top)
                                      : systemMetricForDpi(SM_CYVSCROLL, windowDpi(list));
        const auto pageLines = static_cast<UINT>(std::max(1L, client.bottom / std::max(1, lineHeight)));
        const bool page = lines >= pageLines;
        const int distance = wheelRemainder + delta * static_cast<int>(page ? 1 : lines);
        const int steps = distance / WHEEL_DELTA;
        wheelRemainder = distance % WHEEL_DELTA;
        if (page) {
            for (int i = 0; i < std::abs(steps); ++i)
                SendMessageW(list, WM_VSCROLL, steps > 0 ? SB_PAGEUP : SB_PAGEDOWN, 0);
        } else if (steps) {
            ListView_Scroll(list, 0, -steps * lineHeight);
        }
    }
};

bool handleTouchMessage(ListScroll& state, UINT msg, WPARAM w, LPARAM l) {
    HWND list = state.list;
    // Native tile view only selects the artwork and its label. Extend a tap
    // through the rest of the row without turning a swipe into a selection.
    if (state.albumRows && (msg == WM_LBUTTONDOWN || msg == WM_LBUTTONDBLCLK) && !(w & (MK_CONTROL | MK_SHIFT))) {
        LVHITTESTINFO hit{};
        hit.pt = {static_cast<short>(LOWORD(l)), static_cast<short>(HIWORD(l))};
        RECT icon{};
        if (ListView_GetItemRect(list, 0, &icon, LVIR_ICON)) {
            state.pressPoint = hit.pt;
            hit.pt.x = (icon.left + icon.right) / 2;
            const int row = ListView_HitTest(list, &hit);
            if (row >= 0) {
                if (msg == WM_LBUTTONDBLCLK) {
                    NMITEMACTIVATE activate{};
                    activate.hdr = {list, static_cast<UINT_PTR>(GetDlgCtrlID(list)), NM_DBLCLK};
                    activate.iItem = row;
                    SendMessageW(GetParent(list), WM_NOTIFY, activate.hdr.idFrom, reinterpret_cast<LPARAM>(&activate));
                } else {
                    SetFocus(list);
                    SetCapture(list);
                    state.pressedRow = row;
                }
                return true;
            }
        }
    }
    if (state.pressedRow >= 0) {
        if (msg == WM_LBUTTONUP) {
            const int row = state.pressedRow;
            state.pressedRow = -1;
            if (GetCapture() == list) ReleaseCapture();
            if (row < ListView_GetItemCount(list)) {
                ListView_SetItemState(list, -1, 0, LVIS_SELECTED | LVIS_FOCUSED);
                ListView_SetItemState(list, row, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
            }
            return true;
        }
        const bool moved = msg == WM_MOUSEMOVE &&
            (std::abs(static_cast<short>(LOWORD(l)) - state.pressPoint.x) > systemMetricForDpi(SM_CXDRAG, windowDpi(list)) ||
             std::abs(static_cast<short>(HIWORD(l)) - state.pressPoint.y) > systemMetricForDpi(SM_CYDRAG, windowDpi(list)));
        if (moved || msg == WM_CAPTURECHANGED || msg == WM_CANCELMODE || msg == LVM_DELETEALLITEMS || msg == WM_GESTURE) {
            const int row = state.pressedRow;
            state.pressedRow = -1;
            if (GetCapture() == list) ReleaseCapture();
            // Windows tags mouse messages promoted from touch with MI_WP_SIGNATURE and the touch bit.
            const bool touch = (GetMessageExtraInfo() & 0xffffff80) == 0xff515780;
            if (moved && (w & MK_LBUTTON) && !touch) {
                NMLISTVIEW drag{};
                drag.hdr = {list, static_cast<UINT_PTR>(GetDlgCtrlID(list)), LVN_BEGINDRAG};
                drag.iItem = row;
                drag.ptAction = {static_cast<short>(LOWORD(l)), static_cast<short>(HIWORD(l))};
                SendMessageW(GetParent(list), WM_NOTIFY, drag.hdr.idFrom, reinterpret_cast<LPARAM>(&drag));
                return true;
            }
        }
    }
    if (state.touchPanning && msg == WM_GESTURE) {
        auto handle = reinterpret_cast<HGESTUREINFO>(l);
        GESTUREINFO info{};
        info.cbSize = sizeof(info);
        if (GetGestureInfo(handle, &info) && info.dwID == GID_PAN) {
            const int y = info.ptsLocation.y;
            if (!(info.dwFlags & GF_BEGIN) && state.lastPanY)
                ListView_Scroll(list, 0, *state.lastPanY - y);
            if (info.dwFlags & GF_END) state.lastPanY.reset();
            else state.lastPanY = y;
            CloseGestureInfoHandle(handle);
            return true;
        }
    }
    return false;
}

LRESULT CALLBACK listProc(HWND list, UINT msg, WPARAM w, LPARAM l, UINT_PTR id, DWORD_PTR data) {
    auto& state = *reinterpret_cast<ListScroll*>(data);
    if (handleTouchMessage(state, msg, w, l)) return 0;
    const bool redirected = state.directWheel && msg == state.directWheel;
    if (redirected || msg == WM_MOUSEWHEEL) {
        state.wheel(GET_WHEEL_DELTA_WPARAM(w));
        return redirected ? TRUE : 0;
    }
    if (msg == LVM_SCROLL && l && (GetWindowLongPtrW(list, GWL_STYLE) & LVS_TYPEMASK) == LVS_REPORT) {
        // A precision touchpad posts pixel deltas; a report list moves in whole rows.
        RECT row{};
        if (ListView_GetItemRect(list, 0, &row, LVIR_BOUNDS) && row.bottom > row.top) {
            const int height = row.bottom - row.top;
            const long long pixels = static_cast<long long>(l) + state.rowRemainder;
            state.rowRemainder = static_cast<int>(pixels % height);
            l = static_cast<LPARAM>(std::clamp<long long>(pixels - state.rowRemainder, INT_MIN, INT_MAX));
            if (!w && !l) return TRUE;
        }
    }
    if (msg == WM_NCDESTROY) {
        RemoveWindowSubclass(list, listProc, id);
        delete &state;
        return DefSubclassProc(list, msg, w, l);
    }
    if (msg == state.sync) {
        state.pending = false;
        state.fitHorizontalBar();
        return 0;
    }
    switch (msg) {
    case LVM_SETVIEW: state.rowRemainder = 0; [[fallthrough]];
    case WM_PAINT: case WM_SIZE: case WM_STYLECHANGED: case LVM_SETITEMCOUNT: case LVM_SETCOLUMNWIDTH:
        state.schedule();
    }
    return DefSubclassProc(list, msg, w, l);
}

} // namespace

bool listCanScroll(HWND list, int bar) {
    SCROLLINFO info{};
    info.cbSize = sizeof(info);
    info.fMask = SIF_RANGE | SIF_PAGE;
    return GetScrollInfo(list, bar, &info) && info.nPage &&
           static_cast<long long>(info.nMax) - info.nMin + 1 > info.nPage;
}

int listViewportWidth(HWND list) {
    RECT client{}, outer{};
    GetClientRect(list, &client);
    GetWindowRect(list, &outer);
    // SysListView32 calculates its page with system metrics. WACUP may
    // paint a narrower scrollbar in that same window.
    int width = outer.right - outer.left;
    if (listCanScroll(list, SB_VERT))
        width -= systemMetricForDpi(SM_CXVSCROLL, windowDpi(list));
    return std::max(0, std::min<int>(client.right, width));
}

bool handleSkinnedListTouch(HWND list, UINT msg, WPARAM w, LPARAM l) {
    if (msg != WM_LBUTTONDOWN && msg != WM_LBUTTONDBLCLK && msg != WM_LBUTTONUP && msg != WM_MOUSEMOVE &&
        msg != WM_GESTURE && msg != WM_CANCELMODE && msg != WM_CAPTURECHANGED) return false;
    DWORD_PTR data{};
    return GetWindowSubclass(list, listProc, reinterpret_cast<UINT_PTR>(list), &data) &&
           handleTouchMessage(*reinterpret_cast<ListScroll*>(data), msg, w, l);
}

void setTouchListLayout(HWND list, bool enabled, bool albumRows) {
    DWORD_PTR data{};
    if (!GetWindowSubclass(list, listProc, reinterpret_cast<UINT_PTR>(list), &data)) return;
    auto& state = *reinterpret_cast<ListScroll*>(data);
    state.albumRows = albumRows;
    if (!albumRows && state.pressedRow >= 0) {
        state.pressedRow = -1;
        if (GetCapture() == list) ReleaseCapture();
    }
    if (state.touchPanning == enabled) return;
    if (enabled) {
        UINT count = 1;
        if (!GetGestureConfig(list, 0, GCF_INCLUDE_ANCESTORS, &count, &state.previousPan, sizeof(GESTURECONFIG))) return;
        GESTURECONFIG pan{GID_PAN, GC_PAN | GC_PAN_WITH_SINGLE_FINGER_VERTICALLY | GC_PAN_WITH_INERTIA,
                          GC_PAN_WITH_SINGLE_FINGER_HORIZONTALLY};
        if (!SetGestureConfig(list, 0, 1, &pan, sizeof(pan))) return;
    } else {
        SetGestureConfig(list, 0, 1, &state.previousPan, sizeof(GESTURECONFIG));
    }
    state.touchPanning = enabled;
    state.lastPanY.reset();
}

void attachListScrollbars(HWND list) {
    auto state = std::make_unique<ListScroll>();
    state->list = list;
    if (SetWindowSubclass(list, listProc, reinterpret_cast<UINT_PTR>(list), reinterpret_cast<DWORD_PTR>(state.get()))) {
        // Windows uses the list's native vertical scrollbar to route touchpad pans.
        MLSkinnedScrollWnd_ShowVertBar(list, TRUE);
        state.release()->schedule();
    }
}

} // namespace tangerine
