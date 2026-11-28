#pragma once

#include "profiles.hpp"

class ComponentAPI;
class RootWnd;

namespace tangerine::winamp3 {
inline constexpr GUID libraryWindowId{0x6b0edf80, 0xc9a5, 0x11d3, {0x9f, 0x26, 0x00, 0xc0, 0x4f, 0x39, 0xff, 0xc6}};
bool updateLibrarySources(ComponentAPI* host, Profiles& profiles);
bool selectEnabledLibrarySources(ComponentAPI* host, RootWnd* library);
void releaseLibrarySources(ComponentAPI* host);
}
