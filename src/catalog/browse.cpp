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

} // namespace tangerine
