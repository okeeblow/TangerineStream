#pragma once

#include "host/host_library.hpp"
#include "core/model.hpp"
#include "ui/dpi.hpp"

namespace tangerine {

// Keep the embed state alive as long as the host's skin owns the frame.
struct SkinnedToolFrame {
    embedWindowState embed{};
    HWND frame = nullptr, form = nullptr;

private:
    HWND ownerRoot_ = nullptr, playerRoot_ = nullptr;
public:
    void hide() const;
    void show(HWND player, HWND owner, HINSTANCE module, int resource, DLGPROC procedure,
              LPARAM state, const std::wstring& caption, int width, int height);
};
}
