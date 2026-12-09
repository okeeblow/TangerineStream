#include "player_profile_fixture.hpp"
#include <algorithm>
#include <mutex>

namespace demo {
namespace {
struct SettingsFixture {
    std::mutex mutex;
    std::map<std::string,std::string> players,profiles;
};
void require(bool ok,const char* why) {if (!ok) throw Error(why);}
template<class F> bool denied(F action) {try {action();} catch (const Error&) {return true;} return false;}
}
void registerPlayerProfiles(httplib::Server& http,const std::string& token,const std::string& owner,
                            const std::atomic_bool& admin,const std::atomic_bool& configured) {
    auto fixture=std::make_shared<SettingsFixture>();
    auto player=[&](std::string id,std::string user,std::string userId,std::string name) {
        return "{\"id\":"+jsonString(id)+",\"userId\":"+jsonString(userId)+",\"userName\":"+jsonString(user)+
            ",\"name\":"+jsonString(name)+R"(,"client":"WACUP","userAgent":"Fixture","lastSeen":"2026-12-08T12:34:00Z","ip":"127.0.0.1","transcodingId":"aac","maxBitRate":192,"reportRealPath":false,"scrobbleEnabled":true,"hasApiKey":true})";
    };
    fixture->players["home"]=player("home",owner,"fixture-owner","Listening room");
    fixture->players["away"]=player("away","another listener","someone-else","Portable player");
    fixture->profiles["aac"]=R"({"id":"aac","name":"AAC audio","command":"fixture encoder","targetFormat":"aac","defaultBitRate":192})";
    auto route=[fixture,token,&admin,&configured](const httplib::Request& req,httplib::Response& res){
        if (req.get_header_value("x-nd-authorization")!="Bearer "+token) {res.status=401;return;}
        std::lock_guard lock(fixture->mutex);
        bool profiles=req.matches[1]=="transcoding";
        auto& records=profiles?fixture->profiles:fixture->players;
        if (req.method=="OPTIONS") {
            res.set_header("Allow","GET");
            if (configured) res.set_header("Allow","POST");
            res.status=405;
            return;
        }
        if (profiles && req.method!="GET" && (!admin || !configured)) {res.status=configured?403:405;return;}
        auto id=req.matches.size()>2 ? req.matches[2].str() : "";
        const bool create=req.method=="POST";
        if (create) id=tangerine::randomHex();
        auto found=records.find(id);
        if (!id.empty() && !create && found==records.end()) {res.status=404;return;}
        auto render=[&](const std::string& json) {
            simdjson::dom::parser parser;
            auto value=parser.parse(json).value();
            if (!profiles && !admin && field(value,"userId")!="fixture-owner") return std::string{};
            if (profiles && !admin)
                return "{\"name\":"+jsonString(field(value,"name"))+",\"command\":\"\",\"id\":"+jsonString(field(value,"id"))+
                    ",\"defaultBitRate\":"+std::to_string(value["defaultBitRate"].get_int64().value())+
                    ",\"targetFormat\":"+jsonString(field(value,"targetFormat"))+"}";
            return json;
        };
        if (found!=records.end() && render(found->second).empty()) {res.status=404;return;}
        if (req.method=="GET") {
            if (found!=records.end()) {res.set_content(render(found->second),"application/json");return;}
            std::string rows="[";
            int index=0;
            int first=req.has_param("_start")?std::stoi(req.get_param_value("_start")):0;
            int end=req.has_param("_end")?std::stoi(req.get_param_value("_end")):INT_MAX;
            for (const auto& [key,record]:records) {
                auto visible=render(record);
                if (visible.empty()) continue;
                int row=index++;
                if (row<first || row>=end) continue;
                if (rows.size()>1) rows+=',';
                rows+=visible;
            }
            res.set_content(rows+"]","application/json");
            return;
        }
        if (req.method=="DELETE") {records.erase(id);res.set_content("{}","application/json");return;}
        simdjson::dom::parser parser,previous;
        auto record=parser.parse(req.body).value();
        if (field(record,"name").empty() || (profiles && (field(record,"targetFormat").empty() || field(record,"command").empty()))) {
            res.status=422;return;
        }
        std::string value=req.body;
        value.pop_back();
        value+=",\"id\":"+jsonString(id);
        if (!profiles) {
            auto old=previous.parse(found->second).value();
            // Reject accidental key writes and incomplete player replacements.
            if (!record["apiKey"].error() || field(old,"userId")!=field(record,"userId") ||
                field(old,"lastSeen")!=field(record,"lastSeen") || field(old,"client")!=field(record,"client")) {
                res.status=422;return;
            }
            value+=",\"hasApiKey\":true,\"userName\":"+jsonString(field(old,"userName"));
        }
        records[id]=value+"}";
        res.set_content("{\"id\":"+jsonString(id)+"}","application/json");
    };
    http.Get(R"(/api/(player|transcoding))",route);
    http.Options(R"(/api/(transcoding))",route);
    http.Post(R"(/api/(transcoding))",route);
    http.Get(R"(/api/(player|transcoding)/([^/]+))",route);
    http.Put(R"(/api/(player|transcoding)/([^/]+))",route);
    http.Delete(R"(/api/(player|transcoding)/([^/]+))",route);
}

void checkPlayerProfiles(tangerine::ServerApi& api,bool admin) {
    using namespace tangerine;
    auto directory=api.playerDirectory(PlayerAdminPage::players);
    require(directory.players.size()==(admin?2:1),"Incorrect player visibility for this role");
    auto profiles=api.playerDirectory(PlayerAdminPage::profiles);
    require(profiles.profiles.size()==1 && profiles.editProfiles==admin,"Incorrect transcoding permissions");
    if (!admin) {
        const auto player=directory.players.front();
        require(player.ownerId=="fixture-owner" && profiles.profiles.front().command.empty(),"Foreign player or protected command disclosed");
        auto edited=player;
        edited.name="Listening room & hall";
        edited.profileId.clear();
        edited.maxKbps=0;
        edited.realPaths=true;
        edited.submitListens=false;
        api.savePlayer(player,edited);
        require(denied([&]{api.removePlayer(player);}),"Deleted a player with changed settings");
        directory=api.playerDirectory(PlayerAdminPage::players);
        const auto& saved=directory.players.front();
        require(saved.name==edited.name && saved.profileId.empty() && saved.realPaths && !saved.submitListens &&
                !saved.maxKbps && saved.hasApiKey,"Player update did not preserve registration or key");
        require(denied([&]{api.removeTranscoding(profiles.profiles.front());}),"Non-admin deleted a profile");
        return;
    }
    TranscodingProfile original,edited{"","Fixture profile","fixture","unexecuted fixture template",111};
    auto id=api.saveTranscoding(original,edited);
    auto find=[&]{
        auto fresh=api.playerDirectory(PlayerAdminPage::profiles);
        for (const auto& item:fresh.profiles) if (item.id==id) return item;
        throw Error("Missing saved transcoding profile");
    };
    original=find();
    edited=original;
    edited.defaultKbps=137;
    api.saveTranscoding(original,edited);
    require(denied([&]{api.removeTranscoding(original);}),"Deleted a changed transcoding profile");
    auto saved=find();
    require(saved.defaultKbps==137 && saved.command==edited.command,"Lost transcoding fields");
    api.removeTranscoding(saved);
    auto away=std::find_if(directory.players.begin(),directory.players.end(),[](const auto& p){return p.ownerId!="fixture-owner";});
    require(away!=directory.players.end(),"Administrator could not see another user's player");
    api.removePlayer(*away);
    require(api.playerDirectory(PlayerAdminPage::players).players.size()==1 && api.playerDirectory(PlayerAdminPage::profiles).profiles.size()==1,
            "Player or profile removal affected other records");
    std::cout<<"PASS registered player ownership, safe edits, key preservation, and transcoding profile CRUD"<<std::endl;
}
}
