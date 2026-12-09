#pragma once

#include "host/host_library.hpp"
#include "core/model.hpp"
#include "ui/dpi.hpp"

namespace tangerine {

// Keep the embed state alive as long as the host's skin owns the frame.
struct SkinnedToolFrame {
    embedWindowState embed{};
    HWND frame = nullptr, form = nullptr;

    void show(HWND player, HWND owner, HINSTANCE module, int resource, DLGPROC procedure,
              LPARAM state, const std::wstring& caption, int width, int height) {
        const bool creating = !IsWindow(form);
        if (creating) {
            RECT anchor{};
            GetWindowRect(owner, &anchor);
            const auto dpi = windowDpi(owner);
            embed = {};
            embed.r = {anchor.left, anchor.top, anchor.left + MulDiv(width, dpi, 96), anchor.top + MulDiv(height, dpi, 96)};
            embed.flags = EMBED_FLAGS_NOWINDOWMENU;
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
        if (creating) {
            // Modern skins wrap the classic embed in a top-level container.
            auto container = GetAncestor(form, GA_ROOT);
            const auto dpi = windowDpi(container);
            if (container != GetAncestor(player, GA_ROOT))
                SetWindowPos(container, nullptr, 0, 0, MulDiv(width, dpi, 96), MulDiv(height, dpi, 96),
                             SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
        }
        SetForegroundWindow(frame);
    }
};
}
