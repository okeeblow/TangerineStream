#pragma once

#include <windows.h>

namespace tangerine {

// Presents the native panes as one image while their child windows move.
class SplitPanePreview {
public:
    SplitPanePreview() = default;
    SplitPanePreview(const SplitPanePreview&) = delete;
    SplitPanePreview& operator=(const SplitPanePreview&) = delete;
    ~SplitPanePreview() { close(); }

    bool visible() const { return window_ != nullptr; }
    bool present(HWND view, const RECT& panes);
    void close();

private:
    HWND window_ = nullptr;
    HDC buffer_ = nullptr;
    HBITMAP bitmap_ = nullptr;
    SIZE size_{};
};

} // namespace tangerine
