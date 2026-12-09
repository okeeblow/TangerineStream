#pragma once
#include <string>
#include <vector>

namespace tangerine {
enum class PlayerAdminPage { players, profiles };

struct RegisteredPlayer {
    std::string id, name, ownerId, ownerName, client, profileId;
    int maxKbps = 0;
    bool submitListens = false, realPaths = false, hasApiKey = false;
};

struct TranscodingProfile {
    std::string id, name, format, command;
    int defaultKbps = 0;
};

struct PlayerDirectory {
    std::vector<RegisteredPlayer> players;
    std::vector<TranscodingProfile> profiles;
    bool editProfiles = false;
};
}
