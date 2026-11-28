#pragma once

#include "profiles.hpp"

class ComponentAPI;

namespace tangerine::winamp3 {
bool updateLibrarySources(ComponentAPI* host, Profiles& profiles);
void releaseLibrarySources(ComponentAPI* host);
}
