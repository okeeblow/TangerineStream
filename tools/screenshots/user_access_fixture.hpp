#pragma once
#include "demo.hpp"
#include <httplib.h>

namespace demo {
void registerUserDirectory(httplib::Server& server,const std::string& token,const std::string& login,
                           const std::atomic_bool& accountIsAdmin);
void checkUserDirectory(tangerine::ServerApi& api);
}
