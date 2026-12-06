#pragma once

#include "network/server.hpp"
#include <future>

namespace tangerine {
class HostLibrary;
class Store;

struct JukeboxSelection {
    std::vector<std::string> songs;
    std::vector<BrowseLocation> collections;
};

class JukeboxController {
public:
    void open(HWND owner, HINSTANCE module, const HostLibrary& library, Store& store, HttpClient& http,
              const Server& account, JukeboxSelection selection = {});
private:
    // A request can finish after Close. Serialize the next window behind it.
    std::future<JukeboxQueue> request_;
};
}
