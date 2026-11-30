#pragma once

#include "core/model.hpp"

namespace tangerine {

class ServerApi;
class Store;

// A refresh requires a server response. Store the complete playlist page before filtering it for display.
BrowsePage fetchCatalogPage(Store& store, ServerApi& api, Id server, const BrowseLocation& location,
                            const std::string& query = {}, int offset = 0);

} // namespace tangerine
