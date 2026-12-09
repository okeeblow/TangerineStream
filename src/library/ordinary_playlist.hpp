#pragma once

#include "network/server.hpp"
#include "ui/skinned_tool_frame.hpp"
#include <future>

namespace tangerine {
class Store;
class CatalogSync;

class OrdinaryPlaylistWindow {
public:
    ~OrdinaryPlaylistWindow();
    void open(HWND player, HWND owner, HINSTANCE module, const HostLibrary& host, Store& store,
              HttpClient& http, CatalogSync& catalog, std::vector<Server> servers, const std::string& id);
    bool drop(POINT screen, bool released, const std::vector<BrowseLocation>& albums, const std::vector<Track>& tracks);
private:
    struct Result {
        OrdinaryPlaylist playlist;
        std::wstring error, imported;
        bool deleted = false;
    };
    using Mutation = std::function<std::string(ServerApi&)>;
    enum class AfterWrite { reload, close, imported };
    void request(Mutation mutate = {}, AfterWrite after = AfterWrite::reload);
    void finish();
    void controls();
    void layout();
    void command(int id);
    static INT_PTR CALLBACK dialog(HWND, UINT, WPARAM, LPARAM);
    SkinnedToolFrame window_;
    const HostLibrary* host_ = nullptr;
    Store* store_ = nullptr;
    HttpClient* http_ = nullptr;
    CatalogSync* catalog_ = nullptr;
    std::vector<Server> servers_;
    OrdinaryPlaylist playlist_;
    std::future<Result> job_;
    bool loaded_ = false, confirming_ = false, createUnconfirmed_ = false;
    int selectRow_ = -1;
};
}
