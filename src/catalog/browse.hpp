#pragma once

#include "core/model.hpp"
#include <map>
#include <memory>

namespace tangerine {

class HttpClient;
class ServerApi;
class Store;

// A refresh requires a server response. Store the complete playlist page before filtering it for display.
BrowsePage fetchCatalogPage(Store& store, ServerApi& api, Id server, const BrowseLocation& location,
                            const std::string& query = {}, int offset = 0);

struct BrowseResult {
    BrowsePage page;
    std::string error;
    bool cached = false;
    bool restart = false;
};

// Keep one browser per browse worker so successive pages can reuse its server sessions.
class CatalogBrowser {
public:
    CatalogBrowser(Store& store, HttpClient& http);
    ~CatalogBrowser();
    BrowseResult browse(Id server, const BrowseLocation& location, const std::string& query,
                        int offset, bool continueFromCache);

private:
    struct Session {
        Server profile;
        std::unique_ptr<ServerApi> api;
    };
    ServerApi& connection(Id server);

    Store& store_;
    HttpClient& http_;
    std::map<Id, Session> sessions_;
};

} // namespace tangerine
