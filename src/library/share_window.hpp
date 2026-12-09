#pragma once

#include "ui/skinned_tool_frame.hpp"
#include "network/server.hpp"
#include <future>

namespace tangerine {
class Store;
class ShareWindow {
public:
    ~ShareWindow();
    void open(HWND player, HWND owner, HINSTANCE module, const HostLibrary& library, Store& store, HttpClient& http, const Server& server);
private:
    enum class Action { refresh, save, revoke };
    static INT_PTR CALLBACK dialog(HWND, UINT, WPARAM, LPARAM);
    const ManagedShare* selected() const;
    void request(Action action);
    void display(std::vector<ManagedShare> shares);
    void select();
    void controls();
    void layout();
    SkinnedToolFrame window_;
    const HostLibrary* library_ = nullptr;
    Store* store_ = nullptr;
    HttpClient* http_ = nullptr;
    Server server_;
    std::future<std::vector<ManagedShare>> pending_;
    std::vector<ManagedShare> shares_;
    std::string selectedId_, confirmId_;
    bool ready_ = false, populating_ = false;
};
}
