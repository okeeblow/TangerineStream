#include "catalog/collection.hpp"
#include "catalog/browse.hpp"
#include "catalog/browse_sort.hpp"
#include "network/server.hpp"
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
    auto collect = [&](auto& visit, const BrowseLocation& location) -> void {
        auto key = std::make_pair(location.kind, location.id);
        if (!ancestors.insert(key).second) return;
        std::vector<Track> album;
        for (int offset = 0; ; offset += pageSize) {
            BrowsePage page;
            bool remote = location.kind != BrowseKind::offline && !localLocation(location) && store.networkAvailable(server);
            if (remote) {
                try {
                    if (!api) api = http.connect(store.server(server));
                    page = fetchCatalogPage(store, *api, server, location, {}, offset);
                } catch (const ConnectionError&) {
                    store.connectionFailed(server);
                    remote = false;
                }
            }
            if (!remote) page = store.cachedPage(server, location, {}, offset);
            auto& tracks = location.kind == BrowseKind::albumTracks ? album : result;
            for (auto& track : page.tracks)
                if (remote || offlineTracks == OfflineTracks::all || track.bytes > 0) tracks.push_back(std::move(track));
            std::map<std::string, const Track*> songs;
            for (const auto& track : page.relatedTracks) songs.emplace(track.id, &track);
            for (const auto& item : page.items) {
                auto song = songs.find(item.target.id);
                if (item.target.kind == BrowseKind::song && song != songs.end())
                    result.push_back(*song->second);
                else visit(visit, item.target);
            }
            if (!page.more) break;
        }
        if (!album.empty()) {
            sortRows(album, defaultSort(location.kind), false);
            std::move(album.begin(), album.end(), std::back_inserter(result));
        }
        ancestors.erase(key);
    };
    collect(collect, collection);
    return result;
}

} // namespace tangerine
