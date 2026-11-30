#include "ui/split_pane_preview.hpp"

namespace tangerine {

bool SplitPanePreview::present(HWND view, const RECT& panes) {
    SIZE size{panes.right - panes.left, panes.bottom - panes.top};
    if (size_.cx != size.cx || size_.cy != size.cy) close();
    if (size.cx <= 0 || size.cy <= 0) return false;

    // Read the painted pane rectangle, including the scrollbars drawn by the host skin.
    RedrawWindow(view, &panes, nullptr, RDW_INVALIDATE | RDW_FRAME | RDW_ERASE | RDW_ALLCHILDREN | RDW_UPDATENOW);
    const HDC contents = GetDCEx(view, nullptr, DCX_CACHE);
    if (!contents) { close(); return false; }
    if (!window_) {
        buffer_ = CreateCompatibleDC(contents);
        bitmap_ = CreateCompatibleBitmap(contents, size.cx, size.cy);
        if (buffer_ && bitmap_ && SelectObject(buffer_, bitmap_)) {
            window_ = CreateWindowExW(WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
                                      L"Static", nullptr, WS_POPUP | WS_DISABLED, 0, 0, 0, 0, view, nullptr,
                                      reinterpret_cast<HINSTANCE>(GetWindowLongPtrW(view, GWLP_HINSTANCE)), nullptr);
        }
        size_ = size;
    }
    const bool copied = window_ && BitBlt(buffer_, 0, 0, size.cx, size.cy, contents, panes.left, panes.top, SRCCOPY);
    ReleaseDC(view, contents);

    POINT origin{}, screen{panes.left, panes.top};
    ClientToScreen(view, &screen);
    if (!copied || !UpdateLayeredWindow(window_, nullptr, &screen, &size, buffer_, &origin, 0, nullptr, ULW_OPAQUE)) {
        close();
        return false;
    }
    if (!IsWindowVisible(window_)) ShowWindow(window_, SW_SHOWNOACTIVATE);
    return true;
}

void SplitPanePreview::close() {
    if (window_) DestroyWindow(window_);
    if (buffer_) DeleteDC(buffer_);
    if (bitmap_) DeleteObject(bitmap_);
    window_ = nullptr;
    buffer_ = nullptr;
    bitmap_ = nullptr;
    size_ = {};
}

} // namespace tangerine
