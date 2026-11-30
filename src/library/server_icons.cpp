#include "library/server_icons.hpp"
#include "resources/resources.h"
#include <string>

namespace tangerine {

int serverIconResource(std::string_view softwareType) {
    static constexpr struct { std::string_view name; int resource; } icons[] = {
        {"airsonic", IDB_SERVER_AIRSONIC},
        {"airsonicadvanced", IDB_SERVER_AIRSONIC},
        {"ampache", IDB_SERVER_AMPACHE},
        {"astiga", IDB_SERVER_ASTIGA},
        {"beets", IDB_SERVER_BEETS},
        {"beetstream", IDB_SERVER_BEETS},
        {"booksonic", IDB_SERVER_BOOKSONIC},
        {"booksonicair", IDB_SERVER_BOOKSONIC},
        {"nextcloudmusic", IDB_SERVER_CLOUD_MUSIC},
        {"owncloudmusic", IDB_SERVER_CLOUD_MUSIC},
        {"edgesonic", IDB_SERVER_EDGESONIC},
        {"funkwhale", IDB_SERVER_FUNKWHALE},
        {"funoteka", IDB_SERVER_FUNOTEKA},
        {"gaindrive", IDB_SERVER_GAINDRIVE},
        {"gonic", IDB_SERVER_GONIC},
        {"jellyfin", IDB_SERVER_JELLYFIN},
        {"jellysonic", IDB_SERVER_JELLYFIN},
        {"jpsonic", IDB_SERVER_JPSONIC},
        {"koel", IDB_SERVER_KOEL},
        {"lms", IDB_SERVER_LMS},
        {"lightweightmusicserver", IDB_SERVER_LMS},
        {"madsonic", IDB_SERVER_MADSONIC},
        {"melodee", IDB_SERVER_MELODEE},
        {"navidrome", IDB_SERVER_NAVIDROME},
        {"plex", IDB_SERVER_PLEX},
        {"plexsonic", IDB_SERVER_PLEX},
        {"qmmusic", IDB_SERVER_QM_MUSIC},
        {"radiccio", IDB_SERVER_RADICCIO},
        {"radiccioserver", IDB_SERVER_RADICCIO},
        {"subfin", IDB_SERVER_SUBFIN},
        {"subfinplugin", IDB_SERVER_SUBFIN},
        {"subsonic", IDB_SERVER_SUBSONIC},
        {"libresonic", IDB_SERVER_SUBSONIC},
        {"supysonic", IDB_SERVER_SUPYSONIC},
        {"swingmusic", IDB_SERVER_SWINGMUSIC},
        {"swingsonic", IDB_SERVER_SWINGMUSIC},
        {"tocata", IDB_SERVER_TOCATA},
        {"waveflow", IDB_SERVER_WAVEFLOW},
        {"waveflowserver", IDB_SERVER_WAVEFLOW},
    };
    std::string name;
    for (char c : softwareType) {
        if (c == ' ' || c == '-' || c == '_') continue;
        name += (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
    }
    for (const auto& icon : icons)
        if (icon.name == name) return icon.resource;
    return IDB_NAV_SERVER;
}

} // namespace tangerine
