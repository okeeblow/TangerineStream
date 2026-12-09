#pragma once
#include "demo.hpp"
#include <httplib.h>

namespace demo {
void registerPlayerProfiles(httplib::Server& http,const std::string& token,const std::string& owner,
                            const std::atomic_bool& admin,const std::atomic_bool& configured);
void checkPlayerProfiles(tangerine::ServerApi& api,bool admin);
}
