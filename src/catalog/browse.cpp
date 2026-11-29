#include "catalog/browse.hpp"
#include "network/server.hpp"
#include "storage/store.hpp"

#include <algorithm>

namespace tangerine {

BrowsePage fetchCatalogPage(Store& store, ServerApi& api, Id server, const BrowseLocation& location,
                            const std::string& query, int offset) {
    const bool filterPlaylist = location.kind == BrowseKind::playlistTracks && !query.empty();
    const auto remoteQuery = filterPlaylist ? std::string{} : query;
    auto page = api.browse(location, remoteQuery, offset);
    store.rememberPage(server, location, remoteQuery.empty(), offset, page);
    if (filterPlaylist) {
        const auto filter = wide(query);
        auto& tracks = page.tracks;
        tracks.erase(std::remove_if(tracks.begin(), tracks.end(), [&](const Track& track) {
            return !matches(track.title, filter) && !matches(track.artist, filter) && !matches(track.album, filter);
        }), tracks.end());
    }
    return page;
}

CatalogBrowser::CatalogBrowser(Store& store, HttpClient& http) : store_(store), http_(http) {}
CatalogBrowser::~CatalogBrowser() = default;

ServerApi& CatalogBrowser::connection(Id server) {
    auto profile = store_.server(server);
    auto& session = sessions_[server];
    if (!session.api || profile.native != session.profile.native || profile.url != session.profile.url ||
        profile.user != session.profile.user || profile.password != session.profile.password) {
        session.api = http_.connect(profile);
        session.profile = std::move(profile);
    }
    return *session.api;
}

BrowseResult CatalogBrowser::browse(Id server, const BrowseLocation& location, const std::string& query,
                                   int offset, bool continueFromCache) {
    BrowseResult result;
    try {
        if (!continueFromCache && location.kind != BrowseKind::offline && !localLocation(location) &&
            store_.networkAvailable(server)) {
            try {
                result.page = fetchCatalogPage(store_, connection(server), server, location, query, offset);
                return result;
            } catch (const ConnectionError&) {
                store_.connectionFailed(server);
                sessions_.erase(server);
            }
        }
        result.cached = true;
        // Server and cache ordering can differ. Switch to the cache at the start of the list.
        result.restart = !continueFromCache && offset != 0;
        result.page = store_.cachedPage(server, location, query, result.restart ? 0 : offset);
    } catch (const std::exception& error) {
        result.error = error.what();
    }
    return result;
}

} // namespace tangerine
