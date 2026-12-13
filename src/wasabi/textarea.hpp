#pragma once

#include "scrollbar.hpp"

namespace tangerine::wasabi {

// A wrapping Unicode document. The edit owns the text, selection and
// caret; the scrollbar uses its display lines, never document offsets.
class TextArea {
public:
    struct Skin {
        ScrollBar::Skin scroll;
        COLORREF background = GetSysColor(COLOR_WINDOW), text = GetSysColor(COLOR_WINDOWTEXT);
        COLORREF shadow = GetSysColor(COLOR_3DSHADOW), highlight = GetSysColor(COLOR_3DHILIGHT);
    };
    bool attach(HWND pane, const wchar_t* content, UINT directWheel = 0);
    void setSkin(Skin skin);
    HWND edit() const { return edit_; }

private:
    static LRESULT CALLBACK procedure(HWND, UINT, WPARAM, LPARAM, UINT_PTR, DWORD_PTR);
    void layout();
    void paint(HDC dc);
    void sync();
    void scrollTo(int line);
    void wheel(int delta);
    void release();
    HWND pane_ = nullptr, edit_ = nullptr;
    ScrollBar bar_;
    RECT gutter_{};
    int page_ = 1, remainder_ = 0;
    UINT directWheel_ = 0;
    COLORREF background_{}, text_{}, shadow_{}, highlight_{};
};

} // namespace tangerine::wasabi
