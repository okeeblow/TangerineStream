#include "catalog/collection.hpp"
#include "catalog/browse_sort.hpp"
#include "network/server.hpp"
#include "storage/catalog_writer.hpp"
#include "storage/store.hpp"

#include <algorithm>
#include <iterator>
#include <set>

namespace tangerine {

std::vector<Track> resolveCollectionTracks(Store& store, HttpClient& http, const BrowseLocation& collection,
                                           OfflineTracks offlineTracks) {
    const Id server = collection.server;
    std::vector<Track> result;
    std::set<std::pair<BrowseKind, std::string>> ancestors;
    std::unique_ptr<ServerApi> api;
    std::unique_ptr<CatalogWriter> writer;
    auto collect = [&](auto& visit, const BrowseLocation& location) -> void {
        auto key = std::make_pair(location.kind, location.id);
        if (!ancestors.insert(key).second) return;
        bool online = store.networkAvailable(server);
        const bool refresh = online && store.playlistRefreshOnAccess(server, location);
        if (online && location.kind != BrowseKind::offline && !localLocation(location) &&
            (refresh || !store.hasBrowseList(server, location))) {
            try {
                auto profile = store.server(server);
                if (!api) api = http.connect(profile);
                if (!writer) writer = std::make_unique<CatalogWriter>(store.databasePath());
                writer->begin();
                for (int offset = 0; ; offset += pageSize) {
                    auto page = api->browse(location, {}, offset);
                    writer->append(location, page);
                    if (!page.more) break;
                    if (offset > INT_MAX - 2 * pageSize || (page.items.empty() && page.tracks.empty()))
                        throw Error("The server returned an incomplete collection.");
                }
                writer->publish(profile, location, CatalogUpdate::replaceList, {}, nullptr, !refresh);
            } catch (const ConnectionError&) {
                store.connectionFailed(server);
                online = false;
            }
        }
        auto page = store.browseList(server, location, {});
        if (location.kind == BrowseKind::albumTracks) sortRows(page.tracks, defaultSort(location.kind), false);
        for (auto& track : page.tracks)
            if (online || offlineTracks == OfflineTracks::all || track.bytes > 0) result.push_back(std::move(track));
        for (const auto& item : page.items) visit(visit, item.target);
        ancestors.erase(key);
    };
    collect(collect, collection);
    return result;
}

} // namespace tangerine
