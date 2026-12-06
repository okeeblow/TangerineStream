#pragma once
#include <string>

namespace httplib { class Server; }
namespace demo {
struct Loopback;
void checkNavidrome(httplib::Server& http,Loopback loopback,const std::string& user,const std::string& password,const std::string& token);
}
