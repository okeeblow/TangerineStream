#pragma once

#include <map>
#include <set>
#include <string>
#include <vector>

namespace tangerine {

struct ManagedUser {
    std::string id, login, name, email, updated;
    bool admin = false;
    std::set<int> libraries;
};

struct UserDirectory {
    std::string signedIn;
    std::vector<ManagedUser> users;
    std::map<int,std::string> libraries;
    std::set<int> defaultLibraries;
};

}
