#pragma once

#include "core/model.hpp"

namespace tangerine {

class HttpClient;
class Store;

enum class OfflineTracks { downloaded, all };

std::vector<Track> resolveCollectionTracks(Store& store, HttpClient& http, const BrowseLocation& collection,
                                           OfflineTracks offlineTracks);

} // namespace tangerine
