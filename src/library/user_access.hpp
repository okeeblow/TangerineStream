#pragma once

#include "ui/skinned_tool_frame.hpp"
#include "network/server.hpp"
#include <future>

namespace tangerine {
class Store;

class UserAccessWindow {
public:
    ~UserAccessWindow();
    void open(HWND player, HWND owner, HINSTANCE module, const HostLibrary& library,
              Store& store, HttpClient& http, const Server& server);
private:
    enum class Action { load, save, remove };
    struct Result {
        UserDirectory directory;
        std::string selected, message;
    };
    static INT_PTR CALLBACK dialog(HWND,UINT,WPARAM,LPARAM);
    void layout();
    void select();
    void buttons();
    void run(Action action);
    void finish();
    const ManagedUser* selected() const;
    void showStatus(const std::wstring& text);
    SkinnedToolFrame window_;
    const HostLibrary* library_ = nullptr;
    Store* store_ = nullptr;
    HttpClient* http_ = nullptr;
    Server server_;
    UserDirectory directory_;
    std::future<Result> request_;
    bool ready_ = false, confirming_ = false, fillingLibraries_ = false;
};
}
