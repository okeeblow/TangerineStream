#pragma once

#include "core/model.hpp"
#include <windows.h>

namespace tangerine {
class Store;
class CatalogSync;
class HostLibrary;
void attachJumpToFile(HWND library, HWND player, HINSTANCE module, Store& store,
                      HostLibrary& host, int (*playlistPosition)(Id));
void refreshJumpSources();
void refreshJumpCatalog(CatalogSync& sync);
void detachJumpToFile();
}
