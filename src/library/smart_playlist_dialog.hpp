#pragma once
#include "core/model.hpp"
#include <windows.h>

namespace tangerine {
class HostLibrary;
class HttpClient;
class Store;

std::optional<BrowseLocation> editSmartPlaylist(HWND owner, HINSTANCE module, const HostLibrary& library,
    Store& store, HttpClient& http, const std::vector<Server>& accounts, const std::string& playlistId);
}
