#pragma once

#include <windows.h>

namespace tangerine {

// A native modal frame keeps its caption while the Media Library skins its child form.
struct DialogForm {
    HINSTANCE module;
    int resource;
    DLGPROC procedure;
    LPARAM parameter;
};

inline INT_PTR CALLBACK dialogFrameProc(HWND hwnd, UINT message, WPARAM w, LPARAM l) {
    if (message == WM_INITDIALOG) {
        const auto& form = *reinterpret_cast<const DialogForm*>(l);
        const auto child = CreateDialogParamW(form.module, MAKEINTRESOURCEW(form.resource), hwnd,
                                              form.procedure, form.parameter);
        if (!child) { EndDialog(hwnd, -1); return TRUE; }
        SetWindowLongPtrW(hwnd, DWLP_USER, reinterpret_cast<LONG_PTR>(child));
        return TRUE;
    }
    if (message == WM_CLOSE || (message == WM_COMMAND && (LOWORD(w) == IDOK || LOWORD(w) == IDCANCEL))) {
        const auto child = reinterpret_cast<HWND>(GetWindowLongPtrW(hwnd, DWLP_USER));
        if (child) return SendMessageW(child, WM_COMMAND, message == WM_CLOSE ? IDCANCEL : w, l);
    }
    return FALSE;
}

inline INT_PTR showDialogForm(HWND owner, int frame, DialogForm form) {
    return DialogBoxParamW(form.module, MAKEINTRESOURCEW(frame), owner, dialogFrameProc,
                           reinterpret_cast<LPARAM>(&form));
}

} // namespace tangerine
