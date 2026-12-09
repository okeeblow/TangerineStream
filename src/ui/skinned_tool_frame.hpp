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
    HWND player_ = nullptr;
    int width_ = 0, height_ = 0;
    bool waitingForContainer_ = false;
    static constexpr UINT_PTR settleTimer = 0x7452;
    static LRESULT CALLBACK watchSkin(HWND, UINT, WPARAM, LPARAM, UINT_PTR, DWORD_PTR);
    void fit(HWND container) const;
public:
    void show(HWND player, HWND owner, HINSTANCE module, int resource, DLGPROC procedure,
              LPARAM state, const std::wstring& caption, int width, int height);
};
}
