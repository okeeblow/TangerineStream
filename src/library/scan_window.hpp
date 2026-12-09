#pragma once

#include "ui/skinned_tool_frame.hpp"
#include "network/server.hpp"
#include "library/player_profiles.hpp"
#include <future>

namespace tangerine {
class Store;
class ScanWindow {
public:
    ~ScanWindow();
    void open(HWND player, HWND owner, HINSTANCE module, const HostLibrary& library, Store& store, HttpClient& http, const Server& server);
private:
    static INT_PTR CALLBACK dialog(HWND, UINT, WPARAM, LPARAM);
    void request(ScanCommand command);
    void controls();
    void display(const ScanProgress& scan);
    void layout();
    SkinnedToolFrame window_;
    PlayerProfilesWindow players_, profiles_;
    HWND player_ = nullptr;
    HINSTANCE module_ = nullptr;
    const HostLibrary* library_ = nullptr;
    Store* store_ = nullptr;
    HttpClient* http_ = nullptr;
    Server server_;
    std::future<ScanProgress> pending_;
    bool canStart_ = false;
};
}
