#include "textarea.hpp"
#include "ui/dpi.hpp"

#include <commctrl.h>
#include <windowsx.h>
#include <algorithm>

namespace tangerine::wasabi {
namespace {
constexpr UINT_PTR repeatTimer = 1;
constexpr UINT dpiChangedAfterParent = 0x02e3;
int firstLine(HWND edit) {
    return int(SendMessageW(edit, EM_GETFIRSTVISIBLELINE, 0, 0));
}
}

bool TextArea::attach(HWND pane, const wchar_t* content, UINT directWheel) {
    pane_ = pane;
    directWheel_ = directWheel;
    edit_ = CreateWindowExW(0, WC_EDITW, content,
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL,
        0, 0, 0, 0, pane, nullptr, reinterpret_cast<HINSTANCE>(GetWindowLongPtrW(pane, GWLP_HINSTANCE)), nullptr);
    if (!edit_) return false;
    SendMessageW(edit_, WM_SETFONT, SendMessageW(pane, WM_GETFONT, 0, 0), FALSE);
    auto data = reinterpret_cast<DWORD_PTR>(this);
    return SetWindowSubclass(pane, procedure, 1, data) && SetWindowSubclass(edit_, procedure, 1, data);
}

void TextArea::setSkin(Skin skin) {
    bar_.skin = std::move(skin.scroll);
    text_ = skin.text;
    background_ = skin.background;
    shadow_ = skin.shadow;
    highlight_ = skin.highlight;
    layout();
    RedrawWindow(pane_, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN);
}

void TextArea::layout() {
    RECT client{};
    GetClientRect(pane_, &client);
    const auto dpi = windowDpi(pane_);
    const int inset = MulDiv(4, dpi, 96);
    const int height = client.bottom-2*inset, width = client.right-2*inset;
    if (height <= 0 || width <= 0) return;
    HDC dc = GetDC(edit_);
    auto font = SelectObject(dc, reinterpret_cast<HFONT>(SendMessageW(edit_, WM_GETFONT, 0, 0)));
    TEXTMETRICW metrics{};
    GetTextMetricsW(dc, &metrics);
    SelectObject(dc, font);
    ReleaseDC(edit_, dc);
    int line = std::max(1L, metrics.tmHeight);
    page_ = std::max(1, height/line);
    auto wrap = [&](int available) {
        MoveWindow(edit_, inset, inset, std::max(1, available), std::min(height,page_*line), TRUE);
        return int(SendMessageW(edit_, EM_GETLINECOUNT, 0, 0));
    };
    int lines = wrap(width);
    gutter_ = {std::max(1L,client.right-1-bar_.width(dpi)), 1, client.right-1, client.bottom-1};
    if (lines > page_) lines = wrap(gutter_.left-2*inset);
    bar_.layout(gutter_, lines, page_);
    sync();
    InvalidateRect(pane_, nullptr, FALSE);
}

void TextArea::paint(HDC dc) {
    RECT area{};
    GetClientRect(pane_, &area);
    auto brush = static_cast<HBRUSH>(GetStockObject(DC_BRUSH));
    SetDCBrushColor(dc, highlight_);
    FillRect(dc, &area, brush);
    --area.bottom;
    --area.right;
    SetDCBrushColor(dc, shadow_);
    FillRect(dc, &area, brush);
    ++area.left;
    ++area.top;
    SetDCBrushColor(dc, background_);
    FillRect(dc, &area, brush);
    bar_.paint(dc);
}

void TextArea::sync() {
    bar_.setPosition(firstLine(edit_));
    InvalidateRect(pane_, &gutter_, FALSE);
}

void TextArea::scrollTo(int line) {
    bar_.setPosition(line);
    const auto delta = bar_.getPosition()-firstLine(edit_);
    if (delta) SendMessageW(edit_, EM_LINESCROLL, 0, delta);
    else InvalidateRect(pane_, &gutter_, FALSE);
}

void TextArea::wheel(int delta) {
    UINT lines = 3;
    SystemParametersInfoW(SPI_GETWHEELSCROLLLINES, 0, &lines, 0);
    remainder_ += delta*int(std::min(lines, UINT(page_)));
    int steps = remainder_/WHEEL_DELTA;
    remainder_ %= WHEEL_DELTA;
    if (steps) scrollTo(firstLine(edit_)-steps);
}

void TextArea::release() {
    KillTimer(pane_, repeatTimer);
    bar_.release();
    if (GetCapture() == pane_) ReleaseCapture();
    InvalidateRect(pane_, &gutter_, FALSE);
}

LRESULT CALLBACK TextArea::procedure(HWND window, UINT msg, WPARAM w, LPARAM l, UINT_PTR id, DWORD_PTR data) {
    auto& area = *reinterpret_cast<TextArea*>(data);
    auto& bar = area.bar_;
    if (msg == WM_NCDESTROY) RemoveWindowSubclass(window, procedure, id);
    if (msg == WM_MOUSEWHEEL || (area.directWheel_ && msg == area.directWheel_)) {
        area.wheel(GET_WHEEL_DELTA_WPARAM(w));
        return msg == WM_MOUSEWHEEL ? 0 : TRUE;
    }
    if (window == area.edit_) {
        if (msg == WM_KEYDOWN && w == 'A' && GetKeyState(VK_CONTROL) < 0) {
            SendMessageW(window, EM_SETSEL, 0, -1);
            return 0;
        }
        auto result = DefSubclassProc(window, msg, w, l);
        if (msg == WM_SETFONT || msg == WM_SETTEXT) area.layout();
        if (msg == WM_KEYDOWN || msg == EM_LINESCROLL || msg == EM_SCROLLCARET ||
            (msg == WM_MOUSEMOVE && (w & MK_LBUTTON))) area.sync();
        return result;
    }
    switch (msg) {
    case WM_GETTEXT: case WM_GETTEXTLENGTH: case WM_SETTEXT:
        return SendMessageW(area.edit_, msg, w, l);
    case WM_SETFONT:
        SendMessageW(area.edit_, msg, w, l);
        break;
    case WM_CTLCOLORSTATIC: case WM_CTLCOLOREDIT:
        SetTextColor(reinterpret_cast<HDC>(w), area.text_);
        SetBkColor(reinterpret_cast<HDC>(w), area.background_);
        SetDCBrushColor(reinterpret_cast<HDC>(w), area.background_);
        return reinterpret_cast<LRESULT>(GetStockObject(DC_BRUSH));
    case WM_SIZE: case dpiChangedAfterParent:
        area.layout();
        return 0;
    case WM_ERASEBKGND:
        return TRUE;
    case WM_PRINTCLIENT: case WM_PAINT: {
        PAINTSTRUCT ps{};
        HDC dc = w ? reinterpret_cast<HDC>(w) : BeginPaint(window, &ps);
        area.paint(dc);
        if (!w) EndPaint(window, &ps);
        return 0;
    }
    case WM_COMMAND:
        if (HIWORD(w) == EN_VSCROLL) area.sync();
        break;
    case WM_VSCROLL:
        if (LOWORD(w) == SB_THUMBTRACK || LOWORD(w) == SB_THUMBPOSITION)
            area.scrollTo(HIWORD(w));
        else {
            SendMessageW(area.edit_, msg, w, l);
            area.sync();
        }
        return 0;
    case WM_LBUTTONDBLCLK: case WM_LBUTTONDOWN:
        SetFocus(area.edit_);
        if (bar.press({GET_X_LPARAM(l),GET_Y_LPARAM(l)})) {
            SetCapture(window);
            area.scrollTo(bar.getPosition());
            if (!bar.dragging()) SetTimer(window, repeatTimer, GetDoubleClickTime(), nullptr);
        }
        return 0;
    case WM_TIMER:
        if (w != repeatTimer) break;
        if (GetCapture() != window || bar.dragging()) return 0;
        bar.repeat();
        area.scrollTo(bar.getPosition());
        SetTimer(window, repeatTimer, 53, nullptr);
        return 0;
    case WM_MOUSEMOVE: {
        TRACKMOUSEEVENT tracking{sizeof(tracking), TME_LEAVE, window, 0};
        TrackMouseEvent(&tracking);
        bar.move({GET_X_LPARAM(l),GET_Y_LPARAM(l)});
        if (bar.dragging()) area.scrollTo(bar.getPosition());
        else InvalidateRect(window, &area.gutter_, FALSE);
        return 0;
    }
    case WM_MOUSELEAVE:
        if (GetCapture() != window) bar.move({-1,-1});
        InvalidateRect(window, &area.gutter_, FALSE);
        return 0;
    case WM_SHOWWINDOW:
        if (w || GetCapture() != window) break;
        [[fallthrough]];
    case WM_CAPTURECHANGED: case WM_CANCELMODE: case WM_LBUTTONUP:
        area.release();
        return 0;
    }
    return DefSubclassProc(window, msg, w, l);
}

} // namespace tangerine::wasabi
