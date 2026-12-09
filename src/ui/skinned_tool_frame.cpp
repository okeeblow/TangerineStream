#include "ui/skinned_tool_frame.hpp"
#include "ui/dpi.hpp"

namespace tangerine {
LRESULT CALLBACK SkinnedToolFrame::watchSkin(HWND hwnd, UINT msg, WPARAM w, LPARAM l, UINT_PTR subclass, DWORD_PTR data) {
    auto& window = *reinterpret_cast<SkinnedToolFrame*>(data);
    if (msg == WM_NCDESTROY) {
        KillTimer(hwnd, settleTimer);
        RemoveWindowSubclass(hwnd, watchSkin, subclass);
    }
    if (msg == WM_TIMER && w == settleTimer) {
        KillTimer(hwnd, settleTimer);
#ifdef IPC_CB_ONSHOWWND
        // gen_ff can finish unwrapping the previous tool after the next one is
        // shown. At that point the visible new embed no longer has a container.
        if (IsWindowVisible(hwnd)) {
            auto container = GetAncestor(hwnd, GA_ROOT);
            if (!window.waitingForContainer_ && container == window.frame) {
                // Let the player dispatch this outside the form's timer callback.
                // Creating a container synchronously here can reenter gen_ff.
                PostMessageW(window.player_, WM_WA_IPC, reinterpret_cast<WPARAM>(window.frame), IPC_CB_ONSHOWWND);
                window.waitingForContainer_ = true;
                SetTimer(hwnd, settleTimer, 111, nullptr);
            } else if (window.waitingForContainer_ && container != window.frame) {
                window.fit(container);
            }
        }
#endif
        return 0;
    }
    return DefSubclassProc(hwnd, msg, w, l);
}
void SkinnedToolFrame::fit(HWND container) const {
    const auto dpi = windowDpi(container);
    SetWindowPos(container, nullptr, 0, 0, MulDiv(width_, dpi, 96), MulDiv(height_, dpi, 96),
                 SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS);
}
void SkinnedToolFrame::show(HWND player, HWND owner, HINSTANCE module, int resource, DLGPROC procedure,
          LPARAM state, const std::wstring& caption, int width, int height) {
    const bool creating = !IsWindow(form);
    player_ = player;
    width_ = width;
    height_ = height;
    waitingForContainer_ = false;
    if (creating) {
        RECT anchor{};
        GetWindowRect(owner, &anchor);
        const auto dpi = windowDpi(owner);
        embed = {};
        embed.r = {anchor.left, anchor.top, anchor.left + MulDiv(width, dpi, 96), anchor.top + MulDiv(height, dpi, 96)};
        embed.flags = EMBED_FLAGS_NOWINDOWMENU;
#ifdef SET_EMBED_GUID
        // gen_ff identifies live embeds by GUID. Distinct tools (or accounts) can coexist.
        GUID id{};
        if (SUCCEEDED(CoCreateGuid(&id))) SET_EMBED_GUID((&embed), id);
#endif
        frame = reinterpret_cast<HWND>(SendMessageW(player, WM_WA_IPC, reinterpret_cast<WPARAM>(&embed), IPC_GET_EMBEDIF));
        if (!IsWindow(frame)) { frame = nullptr; throw Error("The player could not create a skinned window."); }
        if (!CreateDialogParamW(module, MAKEINTRESOURCEW(resource), frame, procedure, state)) {
            DestroyWindow(frame);
            frame = nullptr;
            throw Error("The player could not open the window.");
        }
        SetWindowSubclass(form, watchSkin, settleTimer, reinterpret_cast<DWORD_PTR>(this));
    }
    SetWindowTextW(frame, caption.c_str());
    ShowWindow(frame, SW_SHOW);
#if defined(IPC_CB_ONSHOWWND) && defined(IPC_FF_GETCONTENTWND)
    auto ownerRoot = GetAncestor(owner, GA_ROOT);
    auto content = reinterpret_cast<HWND>(SendMessageW(player, WM_WA_IPC,
        reinterpret_cast<WPARAM>(ownerRoot), IPC_FF_GETCONTENTWND));
    if (IsWindow(content)) SetTimer(form, settleTimer, 111, nullptr);
#endif
    if (creating) {
        // Modern skins wrap the classic embed in a top-level container.
        auto container = GetAncestor(form, GA_ROOT);
        if (container != GetAncestor(player, GA_ROOT)) fit(container);
    }
    SetForegroundWindow(frame);
}
}
