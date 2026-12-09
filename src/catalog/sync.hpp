#pragma once

#include "core/model.hpp"
#include <memory>
#include <functional>

namespace tangerine {
class Store;
class HttpClient;

struct CatalogState {
    std::uint64_t revision = 0;
    bool pending = false;
    std::string error;
};

class CatalogSync {
public:
    CatalogSync(Store& store, HttpClient& http, std::function<void()> librariesChanged = {});
    ~CatalogSync();
    void configure();
    void request(Id server, const BrowseLocation& location, bool force = false);
    void playlistSaved(Id server, const std::string& playlistId);
    void missingTracksCleared(const Server& server, const std::vector<std::string>& ids);
    bool sharingEnabled(const Server& account);
    CatalogState state(Id server, const BrowseLocation& location);
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
} // namespace tangerine
