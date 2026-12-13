#include "ui/skinned_tool_frame.hpp"
#include "host/skin_layout.hpp"
#include "ui/dpi.hpp"
#include <cmath>

namespace tangerine {
namespace {
// A drag uses the dimensions stored by ifc_window::resize. SetWindowPos
// alone leaves the skin's layout at its original size.
bool resizeSkinLayout(HWND player, HWND container, int width, int height) {
    RECT bounds{};
    if (!GetWindowRect(container, &bounds)) return false;
    return withSkinLayout(player, container, [&](Dispatchable* layout) {
        constexpr int getRenderRatio = 3600, handleRatio = 3620, resize = 3701;
        int scaled = 0;
        layout->_dispatch(handleRatio, &scaled, nullptr, 0);
        if (scaled) {
            double ratio = 1;
            layout->_dispatch(getRenderRatio, &ratio, nullptr, 0);
            if (ratio > 0 && ratio != 1) {
                width = static_cast<int>(std::ceil(width / ratio));
                height = static_cast<int>(std::ceil(height / ratio));
            }
        }
        int x = bounds.left, y = bounds.top, notify = 1;
        void* args[] = {&x, &y, &width, &height, &notify};
        return layout->_dispatch(resize, nullptr, args, 5) != 0;
    });
}
}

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
        const int cx = MulDiv(width, dpi, 96), cy = MulDiv(height, dpi, 96);
        if (container == frame || !resizeSkinLayout(player, container, cx, cy))
            SetWindowPos(container, nullptr, 0, 0, cx, cy, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    }
    SetForegroundWindow(frame);
}
}
