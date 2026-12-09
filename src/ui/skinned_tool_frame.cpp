#include "ui/skinned_tool_frame.hpp"
#include "ui/dpi.hpp"

namespace tangerine {
void SkinnedToolFrame::hide() const {
    // Keep a floating Wasabi container registered while its dialog is hidden.
    // Docked tools must not hide the player or Media Library with them.
    auto root = GetAncestor(frame, GA_ROOT);
    ShowWindow(root && root != ownerRoot_ && root != playerRoot_ ? root : frame, SW_HIDE);
}
void SkinnedToolFrame::show(HWND player, HWND owner, HINSTANCE module, int resource, DLGPROC procedure,
          LPARAM state, const std::wstring& caption, int width, int height) {
    const bool creating = !IsWindow(form);
    playerRoot_ = GetAncestor(player, GA_ROOT);
    ownerRoot_ = GetAncestor(owner, GA_ROOT);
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
    }
    SetWindowTextW(frame, caption.c_str());
    ShowWindow(frame, SW_SHOW);
    auto container = GetAncestor(form, GA_ROOT);
    const bool floating = container != ownerRoot_ && container != playerRoot_;
    if (floating && container != frame && !IsWindowVisible(container)) ShowWindow(container, SW_SHOW);
    if (creating && floating) {
        const auto dpi = windowDpi(container);
        SetWindowPos(container, nullptr, 0, 0, MulDiv(width, dpi, 96), MulDiv(height, dpi, 96),
                     SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    }
    SetForegroundWindow(frame);
}
}
