#pragma once

#include "ui/skinned_tool_frame.hpp"
#include "network/server.hpp"
#include <future>

namespace tangerine {
class HostPlayer;
class Store;

class InternetRadioWindow {
public:
    ~InternetRadioWindow();
    void open(HWND player, HWND owner, HINSTANCE module, const HostLibrary& library, const HostPlayer& host,
              Store& store, HttpClient& http, const Server& server);
private:
    static INT_PTR CALLBACK dialog(HWND, UINT, WPARAM, LPARAM);
    void refresh();
    void playback(bool enqueue);
    void updateButtons();
    void layout();
    SkinnedToolFrame window_;
    const HostLibrary* library_ = nullptr;
    const HostPlayer* player_ = nullptr;
    Store* store_ = nullptr;
    HttpClient* http_ = nullptr;
    Server server_;
    std::vector<RadioStation> stations_;
    std::future<std::vector<RadioStation>> request_;
};
}
