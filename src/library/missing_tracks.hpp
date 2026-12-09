#pragma once

#include "ui/skinned_tool_frame.hpp"
#include "network/server.hpp"
#include <future>

namespace tangerine {
class Store;
class CatalogSync;

class MissingTracksWindow {
public:
    ~MissingTracksWindow();
    void open(HWND player, HWND owner, HINSTANCE module, const HostLibrary& library,
              Store& store, HttpClient& http, CatalogSync& catalog, const Server& server);
private:
    static INT_PTR CALLBACK dialog(HWND, UINT, WPARAM, LPARAM);
    void load(HWND form, std::vector<std::string> ids = {});
    void controls(HWND form);
    void showCount(HWND form);
    void layout(HWND form);
    SkinnedToolFrame window_;
    const HostLibrary* library_ = nullptr;
    HttpClient* http_ = nullptr;
    Store* store_ = nullptr;
    CatalogSync* catalog_ = nullptr;
    Server server_;
    std::vector<Track> tracks_;
    std::future<std::vector<Track>> request_;
    std::vector<std::string> confirmation_;
};

}
