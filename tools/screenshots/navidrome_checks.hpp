#pragma once
#include <string>
#include <atomic>
#include <vector>

namespace httplib { class Server; }
namespace demo {
struct Loopback;
void checkNavidrome(httplib::Server& http,Loopback loopback,const std::string& user,const std::string& password,
                    const std::string& token,std::atomic_bool& jukeboxAllowed,std::atomic_bool& sharingEnabled,
                    std::atomic_bool& accountIsAdmin,const std::vector<std::string>& songs,std::atomic_bool& transcodingConfigured);
}
