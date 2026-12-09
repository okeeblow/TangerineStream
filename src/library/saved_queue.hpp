#pragma once

#include "network/server.hpp"
#include "ui/skinned_tool_frame.hpp"
#include <future>

namespace tangerine {
class HostPlayer;
class Playback;
class Store;

class SavedQueueWindow {
public:
    ~SavedQueueWindow();
    void open(HWND player, HWND owner, HINSTANCE module, const HostLibrary& library, const HostPlayer& host,
              Store& store, HttpClient& http, Playback& playback, const Server& account);
private:
    enum class Action { refresh, save, restore };
    struct Result {
        SavedPlayQueue queue;
        std::vector<std::wstring> files, titles;
    };
    static INT_PTR CALLBACK dialog(HWND, UINT, WPARAM, LPARAM);
    std::vector<std::wstring> playerFiles() const;
    void start(Action action);
    void finish();
    void buttons();
    void selectAction(Action action);
    void layout();
    SkinnedToolFrame window_;
    HWND player_ = nullptr;
    const HostLibrary* library_ = nullptr;
    const HostPlayer* host_ = nullptr;
    Store* store_ = nullptr;
    HttpClient* http_ = nullptr;
    Playback* playback_ = nullptr;
    Server account_;
    SavedPlayQueue queue_;
    std::future<Result> request_;
    Action action_ = Action::refresh, confirmation_ = Action::refresh;
    bool loaded_ = false, applyRestore_ = false;
    std::vector<std::wstring> beforeRestore_;
};
}
