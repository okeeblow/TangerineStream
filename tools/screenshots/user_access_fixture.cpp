#include "user_access_fixture.hpp"
#include <algorithm>
#include <mutex>

namespace demo {
namespace {
struct Record {
    std::string login,name,email,password;
    bool admin = false;
    int revision = 1;
    std::set<int> libraries;
    std::string filter;
};
struct Directory {
    std::mutex mutex;
    std::map<std::string,Record> users;
};
std::string renderUser(const std::string& id,const Record& user) {
    std::string libs = "[";
    for (int lib : user.libraries) {
        if (libs.size()>1) libs += ',';
        libs += "{\"id\":"+std::to_string(lib)+"}";
    }
    return "{\"id\":"+jsonString(id)+",\"userName\":"+jsonString(user.login)+",\"name\":"+jsonString(user.name)+
        ",\"email\":"+jsonString(user.email)+",\"isAdmin\":"+(user.admin?"true":"false")+",\"updatedAt\":"+
        jsonString(std::to_string(user.revision))+",\"libraries\":"+libs+"],\"scrobbleFilter\":"+jsonString(user.filter)+"}";
}
void require(bool ok,const char* why) {if (!ok) throw Error(why);}
}

void registerUserDirectory(httplib::Server& server,const std::string& token,const std::string& login,
                           const std::atomic_bool& accountIsAdmin) {
    auto data=std::make_shared<Directory>();
    data->users["fixture-owner"]={login,"Administrator","","",true,1,{1,2}};
    data->users["fixture-listener"]={"listener","Listener","","",false,1,{1},"listener filter"};
    auto handler=[data,token,&accountIsAdmin](const httplib::Request& req,httplib::Response& res) {
        if (req.get_header_value("x-nd-authorization")!="Bearer "+token) {res.status=401;return;}
        if (!accountIsAdmin) {res.status=403;return;}
        std::lock_guard lock(data->mutex);
        auto reply=[&](const std::string& json){res.set_content(json,"application/json");};
        const bool listing=req.path=="/api/user";
        const bool libraries=req.path=="/api/library";
        if ((listing || libraries) && req.method=="GET") {
            std::vector<std::string> entries;
            if (listing) {
                for (const auto& [id,user]:data->users) entries.push_back(renderUser(id,user));
            } else entries={R"({"id":1,"name":"Music","defaultNewUsers":true})",R"({"id":2,"name":"Concerts","defaultNewUsers":false})"};
            auto offset=[&](const char* key,int fallback) {
                return req.has_param(key)?std::clamp(std::stoi(req.get_param_value(key)),0,static_cast<int>(entries.size())):fallback;
            };
            std::string page="[";
            for (int i=offset("_start",0);i<offset("_end",entries.size());++i) {
                if (page.size()>1) page+=',';
                page+=entries[i];
            }
            reply(page+"]");
            return;
        }
        const auto id=listing ? tangerine::randomHex() : req.matches[1].str();
        auto found=data->users.find(id);
        if (!listing && found==data->users.end()) {res.status=404;return;}
        if (req.method=="GET") {reply(renderUser(id,found->second));return;}
        if (req.method=="DELETE") {
            data->users.erase(found);
            reply("{}");
            return;
        }
        simdjson::dom::parser parser;
        auto body=parser.parse(req.body).value();
        if (req.path.ends_with("/library")) {
            if (found->second.admin) {res.status=422;return;}
            std::set<int> grants;
            const auto list=body["libraryIds"].get_array().value();
            for (auto item : list) {
                int lib=static_cast<int>(item.get_int64().value());
                if (lib!=1 && lib!=2) {res.status=422;return;}
                grants.insert(lib);
            }
            if (grants.empty()) {res.status=422;return;}
            found->second.libraries=std::move(grants);
            reply("[]");
            return;
        }
        auto login=field(body,"userName");
        const bool duplicate=std::any_of(data->users.begin(),data->users.end(),[&](const auto& entry) {
            return entry.first!=id && entry.second.login==login;
        });
        if (login.empty() || duplicate || (listing && field(body,"password").empty())) {res.status=422;return;}
        auto& record=data->users[id];
        record.login=login;
        record.name=field(body,"name");
        record.email=field(body,"email");
        record.admin=body["isAdmin"].get_bool().value();
        if (!listing && record.filter!=field(body,"scrobbleFilter")) {res.status=422;return;}
        if (auto password=field(body,"password"); !password.empty()) record.password=password;
        if (listing) record.libraries={1};
        if (record.admin) record.libraries={1,2};
        ++record.revision;
        reply("{\"id\":"+jsonString(id)+"}");
    };
    server.Get("/api/user",handler);
    server.Get("/api/library",handler);
    server.Post("/api/user",handler);
    server.Get(R"(/api/user/([^/]+))",handler);
    server.Put(R"(/api/user/([^/]+))",handler);
    server.Put(R"(/api/user/([^/]+)/library)",handler);
    server.Delete(R"(/api/user/([^/]+))",handler);
}

void checkUserDirectory(tangerine::ServerApi& api) {
    auto denied=[](auto action) {
        try {action();} catch (const Error&) {return true;}
        return false;
    };
    auto directory=api.userDirectory();
    require(directory.signedIn=="fixture-owner" && directory.users.size()==2 && directory.libraries.size()==2,
            "Incomplete initial users or libraries");
    auto findUser=[&](const std::string& id) {
        auto latest=api.userDirectory();
        auto user=std::find_if(latest.users.begin(),latest.users.end(),[&](const auto& u){return u.id==id;});
        if (user==latest.users.end()) throw Error("User missing after saving");
        return *user;
    };
    auto self=findUser(directory.signedIn);
    require(denied([&]{api.removeUser(self);}),"Deleted signed-in administrator");
    auto existing=findUser("fixture-listener");
    existing.name="Display name";
    api.saveUser(existing,"");
    require(denied([&]{api.setUserLibraries(existing,{2});}),"Accepted a stale account revision");
    tangerine::ManagedUser user;
    user.login="escapes & spaces";
    user.name="New listener";
    auto id=api.saveUser(user,"fixture pass");
    user=findUser(id);
    require(user.libraries==std::set<int>{1},"New user did not retain the server's defaults");
    api.setUserLibraries(user,{2});
    require(denied([&]{api.setUserLibraries(user,{1,2});}),"Overwrote another library grant");
    user=findUser(id);
    require(user.libraries==std::set<int>{2},"Wrong library retained");
    require(denied([&]{api.setUserLibraries(user,{});}),"Removed a regular user's last library");
    user.admin=true;
    api.saveUser(user,"replacement pass");
    user=findUser(id);
    require(user.admin && denied([&]{api.setUserLibraries(user,{1});}),"Assigned partial access to an administrator");
    api.removeUser(user);
    require(api.userDirectory().users.size()==2,"Deletion changed other users");
    std::cout<<"PASS Navidrome user creation, edits, role changes, scoped grants, stale writes, and removal"<<std::endl;
}
}
