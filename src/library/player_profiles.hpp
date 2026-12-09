#pragma once
#include "network/server.hpp"
#include "ui/skinned_tool_frame.hpp"
#include <future>

namespace tangerine {
class Store;

class PlayerProfilesWindow {
public:
    ~PlayerProfilesWindow();
    void open(PlayerAdminPage page, HWND player, HWND owner, HINSTANCE module, const HostLibrary& library,
              Store& store, HttpClient& http, const Server& server);
private:
    struct Result { PlayerDirectory directory; std::string id, status; };
    using Write = std::function<std::string(ServerApi&)>;
    static INT_PTR CALLBACK dialog(HWND,UINT,WPARAM,LPARAM);
    void fetch(std::string id, Write write = {});
    void finish();
    void layout();
    void select();
    void controls();
    void save();
    void remove();
    int selection() const;
    bool players() const {return page_ == PlayerAdminPage::players;}
    bool offersNew() const {return !players() && directory_.editProfiles;}
    std::string selectedId() const;
    void status(const std::wstring& text);
    SkinnedToolFrame window_;
    PlayerAdminPage page_ = PlayerAdminPage::players;
    const HostLibrary* library_ = nullptr;
    Store* store_ = nullptr;
    HttpClient* http_ = nullptr;
    Server server_;
    PlayerDirectory directory_;
    std::future<Result> pending_;
    bool ready_ = false, confirming_ = false;
};
}
