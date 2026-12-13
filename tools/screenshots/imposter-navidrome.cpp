#include <httplib.h>
#include "demo.hpp"
#include "navidrome_checks.hpp"
#include "smart_playlists.hpp"
#include "managed_shares.hpp"
#include "player_profile_fixture.hpp"
#include "user_access_fixture.hpp"
#include <algorithm>
#include <charconv>
#include <cctype>
#include <cmath>
#include <map>
#include <mutex>
#include <sstream>

namespace demo {
namespace {
using Request = httplib::Request;
using Reply = httplib::Response;

std::string param(const Request& request,const char* key) { return request.get_param_value(key); }
int index(const Request& request,const char* key,int fallback) {
    auto text=param(request,key);
    int result=0;
    auto parsed=std::from_chars(text.data(),text.data()+text.size(),result);
    return parsed.ec==std::errc{} && parsed.ptr==text.data()+text.size() && result>=0 ? result : fallback;
}

void json(Reply& reply,const std::string& body) { reply.set_content(body,"application/json; charset=utf-8"); }
std::string property(const std::string& key,const std::string& value) { return jsonString(key)+":"+value; }
void subsonic(Reply& reply,const std::string& contents={},bool ok=true) {
    json(reply,"{\"subsonic-response\":{\"version\":\"1.16.1\",\"type\":\"navidrome\",\"openSubsonic\":true,\"status\":"+
        jsonString(ok?"ok":"failed")+(contents.empty()?"":","+contents)+"}}");
}
std::string lower(std::string text) {
    std::transform(text.begin(),text.end(),text.begin(),[](unsigned char ch){return static_cast<char>(std::tolower(ch));});
    return text;
}
class Catalog {
public:
    Catalog(const std::filesystem::path& file,bool libraryExample) : db_(file,SQLITE_OPEN_READONLY|SQLITE_OPEN_FULLMUTEX) {
        fixture_.load(db_);
        // The screenshot library can demonstrate a configured tag even when the source server has none.
        auto& sample = fixture_.objects.at({"song",fixture_.playback.at(0)});
        Query shelf(db_, "SELECT json_set(?,'$.tags.library_shelf',json_array('Demo library'))");
        shelf.bind(sample.data).next();
        sample.data = shelf.bytes();
        auto albumWindows=fixture_.poses.find("albumWindows");
        if (albumWindows==fixture_.poses.end()) throw Error("Update the demo library with regenerate-screenshots.bat WACUP rebuild-db.");
        simdjson::dom::parser parser;
        auto views=parser.parse(albumWindows->second).value();
        namePadding_=static_cast<int>(views["name"]["padding"].get_int64().value());
        songCountPadding_=static_cast<int>(views["songCount"]["padding"].get_int64().value());
        yearPadding_=static_cast<int>(views["releaseYear"]["padding"].get_int64().value());
        if (libraryExample) {
            auto& folders=fixture_.collections["folder"];
            folders={};
            for (const auto* name:{"Music","Audiobooks","Lectures","Standup"}) {
                const auto id=std::to_string(++folders.total);
                ObjectKey key{"folder",id};
                fixture_.objects[key]={"folder",id,name,{},"{\"id\":"+id+","+property("name",jsonString(name))+"}"};
                folders.members.push_back(key);
            }
            auto& music=fixture_.collections["library/1"];
            const auto titles=views["playCount"]["titles"].get_array().value();
            for (const auto& title:titles) {
                const auto label=title.get_string().value();
                for (const auto& key:fixture_.collections.at("album").members)
                    if (fixture_.objects.at(key).name==label) music.members.push_back(key);
            }
            music.total=static_cast<int>(music.members.size());
            fixture_.collections["album"]=music;
            auto& songs=fixture_.collections.at("song");
            songs.leadingBlanks=0;
            songs.total=static_cast<int>(songs.members.size());
        } else {
            // Unpictured albums still belong to Music when the client indexes folder membership.
            std::set<std::string> unpictured;
            for (const auto& [key,entry]:fixture_.objects) {
                if (entry.kind!="song") continue;
                simdjson::dom::parser metadata;
                const auto album=field(metadata.parse(entry.data).value(),"albumId");
                if (!album.empty()) unpictured.insert(album);
            }
            auto& albums=fixture_.collections.at("album");
            for (const auto& member:albums.members) unpictured.erase(member.second);
            unpicturedAlbumIds_.assign(unpictured.begin(),unpictured.end());
            for (const auto& [name,list]:fixture_.collections) {
                if ((name=="song" || name.rfind("playlist/",0)==0) && static_cast<int>(list.members.size())<list.total) {
                    unpicturedAlbumIds_.push_back("padding-track-album");
                    break;
                }
            }
            albums.total=std::max(albums.total,static_cast<int>(albums.members.size()+unpicturedAlbumIds_.size()));
            // The photographed artist and genre rows also need a track in the accessible library.
            for (const auto& [collection,fieldName]:std::map<std::string,std::string>{
                     {"artist","artistId"},{"albumartist","albumArtistId"},{"genre","genre"}}) {
                const auto page=list(collection,0,total(collection));
                simdjson::dom::parser metadata;
                const auto entries=metadata.parse(page).get_array().value();
                auto& credits=paddingTrackCredits_[fieldName];
                for (auto row:entries) credits.push_back(field(row,collection=="genre"?"value":"id"));
            }
        }
    }
    std::string pose(const std::string& key) const { return fixture_.poses.at(key); }
    const Fixture& music() const { return fixture_; }
    int total(const std::string& collection) const { return fixture_.collections.at(collection).total; }
    std::string queue() const {
        std::string result="[";
        for (const auto& id:fixture_.playback) {
            if (result.size()>1) result+=',';
            result+=fixture_.objects.at({"song",id}).data;
        }
        return result+"]";
    }
    std::string lyrics(const std::string& id,const std::string& title="",const std::string& artist="") const {
        auto where=fixture_.lyrics.find(id);
        if (where!=fixture_.lyrics.end()) return where->second;
        if (title.empty()) return "[]";
        for (const auto& [track,words]:fixture_.lyrics) {
            const auto& song=fixture_.objects.at({"song",track});
            if (song.name!=title) continue;
            simdjson::dom::parser parser;
            auto metadata=parser.parse(song.data).value();
            if (artist.empty() || field(metadata,"artist")==artist) return words;
        }
        return "[]";
    }
    std::string list(const std::string& name,int start,int count,const std::string& filter="",int* totalOut=nullptr) const {
        auto where=fixture_.collections.find(name);
        if (where==fixture_.collections.end()) {
            if (totalOut) *totalOut=0;
            return "[]";
        }
        const auto& list=where->second;
        const auto needle=lower(filter);
        std::string result="[";
        int emitted=0, index=0;
        auto append=[&](const std::string& object){
            if (emitted++) result+=',';
            result+=object;
        };
        // Two counts stand in for the unphotographed rows. Expand only the requested page.
        auto padTo=[&](int end,bool leading) {
            for (int i=std::max(index,start);i<end && emitted<count;++i) {
                const int blankIndex=leading?i:i-static_cast<int>(list.members.size());
                const bool earlyName=name=="album"?blankIndex<namePadding_:leading;
                const std::string blank=earlyName?" ":"\xe2\xa0\x80"; // U+2800 sorts after the visible titles.
                if (name=="genre") {
                    // OpenSubsonic uses the genre label itself as its key.
                    std::string label=blank;
                    for(unsigned bits=i+1;bits;bits>>=1) label+=bits&1?"\xe2\x80\x8b":"\xe2\x81\xa0";
                    append("{"+property("value",jsonString(label))+"}");
                } else {
                    auto id=jsonString("padding-"+name+"-"+std::to_string(i));
                    if (name=="album" && static_cast<size_t>(blankIndex)<unpicturedAlbumIds_.size())
                        id=jsonString(unpicturedAlbumIds_[blankIndex]);
                    std::string sortFields;
                    if (name=="song" || name.rfind("playlist/",0)==0) sortFields+=",\"albumId\":\"padding-track-album\"";
                    if (name=="song") {
                        for (const auto& [fieldName,values]:paddingTrackCredits_)
                            if (static_cast<size_t>(blankIndex)<values.size()) sortFields+=","+property(fieldName,jsonString(values[blankIndex]));
                    }
                    if (name=="album") {
                        if (leading) sortFields+=",\"playCount\":2147483647";
                        if (blankIndex<songCountPadding_) sortFields+=",\"songCount\":2147483647";
                        if (blankIndex<yearPadding_) sortFields+=",\"releaseYear\":9999";
                    }
                    // Keep a leading track placeholder from falling back to its remote ID.
                    const bool leadingSong=earlyName && (name=="song" || name.rfind("playlist/",0)==0);
                    append("{"+property("id",id)+","+property("name",jsonString(blank))+","+
                           property("title",jsonString(leadingSong ? " \xe2\x81\xa0" : blank))+sortFields+"}");
                }
            }
            index=end;
        };
        if (needle.empty()) padTo(list.leadingBlanks,true);
        for (const auto& key:list.members) {
            const auto& item=fixture_.objects.at(key);
            if (!needle.empty() && lower(item.name).find(needle)==std::string::npos) continue;
            if (index++>=start && emitted<count) append(item.kind=="playlist" ? playlistHeader(item) : item.data);
        }
        if (needle.empty()) padTo(list.total,false);
        if (totalOut) *totalOut=index;
        return result+"]";
    }
    std::string object(const std::string& kind,const std::string& id) {
        auto found=fixture_.objects.find({kind,id});
        if (found!=fixture_.objects.end())
            return kind=="playlist" ? playlistHeader(found->second) : found->second.data;
        // The demo's unphotographed songs still have playable IDs in lists and playlists.
        constexpr std::string_view prefix="padding-";
        const auto separator=id.rfind('-');
        if (kind!="song" || id.compare(0,prefix.size(),prefix)!=0 || separator<prefix.size()) return "{}";
        const auto name=id.substr(prefix.size(),separator-prefix.size());
        const auto collection=fixture_.collections.find(name);
        if (collection==fixture_.collections.end()) return "{}";
        const auto& rows=collection->second;
        if (name!="song" && (rows.members.empty() || rows.members.front().first!="song")) return "{}";
        int slot=0;
        const auto end=id.data()+id.size();
        const auto parsed=std::from_chars(id.data()+separator+1,end,slot);
        if (parsed.ec!=std::errc{} || parsed.ptr!=end || slot<0 || slot>=rows.total ||
            (slot>=rows.leadingBlanks && static_cast<size_t>(slot-rows.leadingBlanks)<rows.members.size())) return "{}";
        const auto page=list(name,slot,1);
        return page.substr(1,page.size()-2);
    }
    bool setPlaylistPublic(const std::string& id,bool visible) {
        if (!fixture_.objects.count({"playlist",id})) return false;
        std::lock_guard lock(visibilityMutex_);
        playlistVisibility_[id]=visible;
        return true;
    }
    bool cover(Reply& reply,const std::string& id) {
        auto found=fixture_.coverAliases.find(id);
        if (found==fixture_.coverAliases.end()) return false;
        Query row(db_,"SELECT data FROM artwork WHERE server=1 AND cover_key=?");
        if (!row.bind(found->second).next()) return false;
        auto bytes=row.bytes();
        auto mime=bytes.compare(0,2,"\xff\xd8")==0?"image/jpeg":bytes.compare(0,4,"RIFF")==0?"image/webp":"image/png";
        reply.set_content(std::move(bytes),mime);
        return true;
    }
private:
    std::string playlistHeader(const Entry& entry) const {
        simdjson::dom::parser parser;
        auto header=parser.parse(entry.data).get_object().value();
        bool visible=false;
        std::string result="{";
        for (auto [key,value]:header) {
            if (key=="public") {
                if (value.get_bool().get(visible)) visible=field(header,"public")=="true";
                continue;
            }
            if (result.size()>1) result+=',';
            result+=property(std::string(key),simdjson::minify(value));
        }
        std::lock_guard lock(visibilityMutex_);
        if (auto it=playlistVisibility_.find(entry.id);it!=playlistVisibility_.end()) visible=it->second;
        return result+",\"public\":"+ (visible ? "true}" : "false}");
    }
    std::vector<std::string> unpicturedAlbumIds_;
    std::map<std::string,std::vector<std::string>> paddingTrackCredits_;
    mutable std::mutex visibilityMutex_;
    std::map<std::string,bool> playlistVisibility_;
    Database db_;
    Fixture fixture_;
    int namePadding_, songCountPadding_, yearPadding_;
};

void visualizationAudio(Reply& reply,int seconds,const std::string& trackId) {
    constexpr unsigned sampleRate=22050;
    const auto frames=static_cast<unsigned>(std::clamp(seconds,1,1800))*sampleRate;
    const auto bytes=frames*2;
    std::string wav="RIFF";
    auto little=[&](unsigned value,int width) {
        for(int i=0;i<width;++i) wav.push_back(static_cast<char>(value>>(8*i)));
    };
    little(36+bytes,4); wav+="WAVEfmt "; little(16,4); little(1,2); little(1,2);
    little(sampleRate,4); little(sampleRate*2,4); little(2,2); little(16,2); wav+="data"; little(bytes,4);
    // A deterministic spectral pattern for each track. Only the screenshot output
    // sink is installed in the player. It discards the PCM after visualization.
    auto seed=std::stoul(tangerine::md5(trackId).substr(0,6),nullptr,16);
    std::string pattern;
    constexpr double tau=6.283185307179586;
    for(unsigned frame=0;frame<sampleRate*2;++frame) {
        const double t=double(frame)/sampleRate;
        double mix=0;
        for(unsigned band=0;band<12;++band) {
            double frequency=(72+(seed>>band)%40)*std::pow(1.49,band);
            double pulse=0.55+0.45*std::cos(tau*(t*(1+band%4)/2+(seed%73+band)*0.16));
            mix+=std::sin(tau*frequency*t)*pulse;
        }
        auto sample=static_cast<uint16_t>(static_cast<int16_t>(mix*2450));
        pattern.push_back(static_cast<char>(sample)); pattern.push_back(static_cast<char>(sample>>8));
    }
    wav.reserve(44+bytes);
    for(unsigned remaining=bytes;remaining;) {
        auto size=std::min<size_t>(remaining,pattern.size());
        wav.append(pattern,0,size);
        remaining-=static_cast<unsigned>(size);
    }
    reply.set_content(std::move(wav),"audio/wav");
}

std::string playlistPage(Catalog& catalog,SmartPlaylists& smart,int start,int count,const std::string& filter,int& total) {
    auto headers=smart.headers(filter);
    const int authored=static_cast<int>(headers.size());
    const int take=std::min(count,std::max(0,authored-start));
    auto existing=catalog.list("playlist",std::max(0,start-authored),count-take,filter,&total);
    total+=authored;
    if (!take) return existing;
    std::string page="[";
    for (int i=0;i<take;++i) {
        if (i) page+=',';
        page+=headers[start+i];
    }
    if (existing.size()>2) page+=',';
    return page+existing.substr(1);
}

// cpp-httplib coalesces identical fields. A queue must preserve repeated song IDs.
std::vector<std::string> orderedSongIds(const Request& request) {
    const auto query=request.target.find('?');
    std::istringstream fields(request.method=="POST" ? request.body :
        query==std::string::npos ? std::string{} : request.target.substr(query+1));
    std::vector<std::string> ids;
    for (std::string field;std::getline(fields,field,'&');)
        if (field.starts_with("id=")) ids.push_back(httplib::detail::decode_url(field.substr(3),true));
    return ids;
}

struct AccountQueue {
    std::mutex mutex;
    std::vector<std::string> ids;
    int current = 0, positionMs = 0;

    void handle(Catalog& catalog,const Request& request,Reply& reply) {
        std::lock_guard lock(mutex);
        const auto route=request.matches[1].str();
        const bool indexed=route.ends_with("ByIndex");
        if (route.starts_with("save")) {
            auto next=orderedSongIds(request);
            for (const auto& id:next) {
                if (catalog.object("song",id)=="{}") return subsonic(reply,R"("error":{"code":70,"message":"Unknown song"})",false);
            }
            const int selected=indexed ? index(request,"currentIndex",0) :
                static_cast<int>(std::find(next.begin(),next.end(),param(request,"current"))-next.begin());
            if (!next.empty() && (selected<0 || static_cast<size_t>(selected)>=next.size()))
                return subsonic(reply,R"("error":{"code":10,"message":"Invalid queue index"})",false);
            ids=std::move(next);
            current=selected;
            positionMs=index(request,"position",0);
            return subsonic(reply);
        }
        std::string queue="{\"position\":"+std::to_string(positionMs);
        if (!ids.empty()) queue+=indexed ? ",\"currentIndex\":"+std::to_string(current) : ",\"current\":"+jsonString(ids.at(current));
        queue+=",\"entry\":[";
        for (size_t i=0;i<ids.size();++i) {if (i) queue+=',';queue+=catalog.object("song",ids[i]);}
        subsonic(reply,property(indexed?"playQueueByIndex":"playQueue",queue+"]}"));
    }
};

struct Jukebox {
    std::mutex mutex;
    std::atomic_bool allowed{true};
    std::vector<std::string> entries;
    int current = -1;
    bool playing = false;
    double gain = 1;

    void control(Catalog& db, const Request& request, Reply& reply) {
        auto fail = [&](const char* reason) {
            subsonic(reply, "\"error\":{\"code\":50,\"message\":" + jsonString(reason) + "}", false);
        };
        std::lock_guard lock(mutex);
        if (!allowed) return fail("Jukebox is unavailable for this account");
        const auto action = param(request, "action");
        if (action == "add") {
            std::vector<std::string> added;
            for (const auto& id : orderedSongIds(request)) {
                auto entry = db.object("song", id);
                if (entry == "{}") return fail("Unknown song ID");
                added.push_back(std::move(entry));
            }
            entries.insert(entries.end(), added.begin(), added.end());
            if (current < 0 && !entries.empty()) current = 0;
        } else if (action == "skip" || action == "remove") {
            const int row = index(request, "index", -1);
            if (row < 0 || static_cast<size_t>(row) >= entries.size()) return fail("Invalid queue index");
            if (action == "skip") current = row;
            else {
                entries.erase(entries.begin() + row);
                if (current == row) { current = -1; playing = false; }
                else if (current > row) --current;
            }
        } else if (action == "start") playing = current >= 0;
        else if (action == "stop") playing = false;
        else if (action == "setGain") {
            const auto input = param(request, "gain");
            double level = 0;
            const auto end = input.data() + input.size();
            const auto result = std::from_chars(input.data(), end, level);
            if (result.ec != std::errc{} || result.ptr != end || !(level >= 0 && level <= 1))
                return fail("Invalid jukebox gain");
            gain = level;
        } else if (action != "get" && action != "status") return fail("Unknown jukebox action");
        std::string data = "{\"currentIndex\":" + std::to_string(current) + ",\"gain\":" +
            tangerine::decimalText(gain) + ",\"position\":0,\"playing\":" + (playing ? "true" : "false");
        if (action == "get" && !entries.empty()) {
            data += ",\"entry\":[";
            for (size_t i = 0; i < entries.size(); ++i) {
                if (i) data += ',';
                data += entries[i];
            }
            data += ']';
        }
        subsonic(reply, property(action == "get" ? "jukeboxPlaylist" : "jukeboxStatus", data + "}"));
    }
};

struct ScanFixture {
    std::mutex mutex;
    unsigned polls = 0;
    bool full = false;
    void status(const Request& request,Reply& reply,bool start) {
        std::lock_guard lock(mutex);
        if (start) {full = param(request,"fullScan")=="true"; polls = 2;}
        const bool running = polls != 0;
        if (running) --polls;
        subsonic(reply,"\"scanStatus\":{\"scanning\":"+std::string(running?"true":"false")+
            ",\"count\":11,\"folderCount\":3,\"lastScan\":\"2026-12-01T12:34:00Z\",\"scanType\":"+
            jsonString(full?"full":"quick")+"}");
    }
};

void rest(Catalog& db,SmartPlaylists& smart,Jukebox& jukebox,ScanFixture& scanner,ManagedShares& shares,bool isAdmin,bool sharingEnabled,const Request& request,Reply& reply) {
    std::string route=request.matches[1];
    auto id=param(request,"id");
    if (route=="getUser" && param(request,"username")==param(request,"u"))
        return subsonic(reply,property("user",std::string("{\"jukeboxRole\":")+(jukebox.allowed?"true":"false")+
            ",\"adminRole\":"+std::string(isAdmin?"true":"false")+",\"downloadRole\":true,\"shareRole\":"+(sharingEnabled?"true}":"false}")));
    if (route=="getInternetRadioStations") {
        auto url="http://"+request.get_header_value("Host")+"/station.wav?channel=1&quality=full";
        return subsonic(reply,"\"internetRadioStations\":{\"internetRadioStation\":[{\"id\":\"1\",\"name\":\"Signal & Sound\",\"streamUrl\":"+
            jsonString(url)+R"(,"homePageUrl":"https://station.invalid/"},{"id":"2","name":"No stream","streamUrl":"file:///not-radio.wav"}]})");
    }
    if (route=="startScan" && !isAdmin) return subsonic(reply,R"("error":{"code":50,"message":"Administrator access required"})",false);
    if (route=="startScan" || route=="getScanStatus") return scanner.status(request,reply,route=="startScan");
    if (route=="getShares") {
        if (!sharingEnabled) return subsonic(reply,R"("error":{"code":50,"message":"Sharing is disabled"})",false);
        return subsonic(reply,"\"shares\":{\"share\":"+shares.list(false,0,INT_MAX)+"}");
    }
    if (route=="createShare") {
        if (!sharingEnabled) return subsonic(reply,R"("error":{"code":50,"message":"Sharing is disabled"})",false);
        bool found=false;
        for (const char* kind:{"song","album","artist","playlist"})
            found |= db.object(kind,id)!="{}";
        if (!found) return subsonic(reply,R"("error":{"code":70,"message":"Unknown share item"})",false);
        return subsonic(reply,"\"shares\":{\"share\":["+shares.create("http://"+request.get_header_value("Host"),param(request,"u"))+"]}");
    }
    if (route=="jukeboxControl") return jukebox.control(db,request,reply);
    if (route=="updatePlaylist") {
        const auto visible=param(request,"public");
        if ((visible!="true" && visible!="false") || !db.setPlaylistPublic(param(request,"playlistId"),visible=="true"))
            return subsonic(reply,"\"error\":{\"code\":70,\"message\":\"Playlist unavailable\"}",false);
        return subsonic(reply);
    }
    if (route=="ping" || route=="scrobble") return subsonic(reply);
    if (route=="getOpenSubsonicExtensions") return subsonic(reply,R"("openSubsonicExtensions":[{"name":"indexBasedQueue","versions":[1]}])");
    if (route=="getCoverArt") { if (!db.cover(reply,id)) reply.status=404; return; }
    if (route=="stream") {
        simdjson::dom::parser parser;
        auto text=db.object("song",id);
        if (text=="{}") {reply.status=404;return;}
        double duration=0;
        auto error=parser.parse(text)["duration"].get_double().get(duration);
        return visualizationAudio(reply,error?30:static_cast<int>(duration),id);
    }
    auto group=[&](const char* outer,const char* key,const std::string& value) {
        subsonic(reply,property(outer,"{"+property(key,value)+"}"));
    };
    if (route=="getStarred2") {
        subsonic(reply,"\"starred2\":{"+property("album",db.list("starred/album",0,INT_MAX))+","+
            property("artist",db.list("starred/artist",0,INT_MAX))+","+property("song",db.list("starred/song",0,INT_MAX))+"}");
    } else if (route=="getAlbum") group("album","song",id=="metadata" ? metadataSongs : db.list("album/"+id,0,INT_MAX));
    else if (route=="getPlaylist") {
        const auto playlist=smart.get(id,true);
        if (!playlist.empty()) return subsonic(reply,property("playlist",playlist));
        auto header=db.object("playlist",id);
        if (header=="{}") return subsonic(reply,"\"error\":{\"code\":70,\"message\":\"Playlist unavailable\"}",false);
        header.pop_back();
        subsonic(reply,property("playlist",header+","+property("entry",db.list("playlist/"+id,0,INT_MAX))+"}"));
    }
    else if (route=="getSong") subsonic(reply,property("song",db.object("song",id)));
    else if (route=="getMusicFolders") {
        auto folders=db.list("folder",0,INT_MAX);
        group("musicFolders","musicFolder",folders=="[]" ? R"([{"id":1,"name":"Music"}])" : folders);
    }
    else if (route=="getIndexes") group("indexes","index","[{\"artist\":"+db.list("folder/"+param(request,"musicFolderId"),0,INT_MAX)+"}]");
    else if (route=="getGenres") group("genres","genre",db.list("genre",0,INT_MAX));
    else if (route=="getPlaylists") {
        int total;
        group("playlists","playlist",playlistPage(db,smart,0,INT_MAX,{},total));
    }
    else if (route=="getArtists") group("artists","index","[{\"artist\":"+db.list("albumartist",0,INT_MAX)+"}]");
    else if (route=="getArtist") group("artist","album",db.list("artist/"+id,0,INT_MAX));
    else if (route=="getMusicDirectory") group("directory","child",id=="metadata" ? metadataSongs : db.list("directory/"+id,0,INT_MAX));
    else if (route=="getAlbumList2") {
        std::string collection="album";
        const auto folder=param(request,"musicFolderId");
        if (!folder.empty() && db.music().collections.count("library/1")) collection="library/"+folder;
        else if (param(request,"type")=="byGenre") collection="genre/"+param(request,"genre");
        group("albumList2","album",db.list(collection,index(request,"offset",0),index(request,"size",10)));
    }
    else if (route=="search3") {
        std::string values;
        for (std::string kind:{"album","artist","song"}) {
            if (!values.empty()) values+=',';
            values+=property(kind,db.list(kind,index(request,(kind+"Offset").c_str(),0),
                index(request,(kind+"Count").c_str(),20),param(request,"query")));
        }
        subsonic(reply,property("searchResult3","{"+values+"}"));
    } else if (route=="getLyricsBySongId") {
        group("lyricsList","structuredLyrics",db.lyrics(id));
    } else if (route=="getLyrics") {
        auto variants=db.lyrics("",param(request,"title"),param(request,"artist"));
        simdjson::dom::parser parser;
        std::string plain;
        const auto lyrics=parser.parse(variants).get_array().value();
        for (auto variant:lyrics) {
            const auto lines=variant["line"].get_array().value();
            for (auto line:lines) plain+=field(line,"value")+"\n";
        }
        group("lyrics","value",jsonString(plain));
    }
    else subsonic(reply,"\"error\":{\"code\":70,\"message\":\"Resource is outside the screenshot fixture\"}",false);
}
} // namespace

void serve(const std::filesystem::path& file,Loopback loopback,const std::string& user,const std::string& password,bool checkNative,bool libraryExample,bool adminExample,bool gallery) {
    Catalog catalog(file,libraryExample);
    SmartPlaylists smart(catalog.music());
    Jukebox jukebox;
    ScanFixture scanner;
    ManagedShares shares;
    AccountQueue savedQueue;
    std::atomic_bool sharingEnabled{true};
    std::atomic_bool accountIsAdmin{adminExample};
    std::mutex missingMutex;
    std::map<std::string,std::string> missingFiles{{"lost & found","Albums/Absent.flac"},
        {"old mix","Singles/Original Mix.flac"},{"control","Live/Encore.flac"}};
    httplib::Server http;
    http.set_address_family(loopback.ipv6?AF_INET6:AF_INET);
    std::mutex streamMutex;
    std::string lastStream;
    http.set_keep_alive_max_count(1);
    auto token=tangerine::randomHex();
    std::atomic_bool transcodingConfigured{true};
    registerPlayerProfiles(http,token,user,accountIsAdmin,transcodingConfigured);
    registerUserDirectory(http,token,user,accountIsAdmin);
    http.new_task_queue=[] {return new httplib::ThreadPool(12);};
    http.Post("/auth/login",[&](const Request& request,Reply& reply) {
        simdjson::dom::parser parser;
        Element body;
        if (parser.parse(request.body).get(body) || field(body,"username")!=user || field(body,"password")!=password)
            reply.status=401;
        else json(reply,"{\"id\":\"fixture-owner\","+property("isAdmin",accountIsAdmin ? "true" : "false")+","+property("token",jsonString(token))+"}");
    });
    auto missing=[&](const Request& request,Reply& reply) {
        if (request.get_header_value("x-nd-authorization")!="Bearer "+token) {reply.status=401;return;}
        if (!accountIsAdmin) {reply.status=403;return;}
        std::lock_guard lock(missingMutex);
        if (request.method=="GET") {
            std::string rows;
            int row=0;
            const auto start=index(request,"_start",0),end=index(request,"_end",100);
            for (const auto& [id,path]:missingFiles) {
                const int slot=row++;
                if (slot<start || slot>=end) continue;
                if (!rows.empty()) rows+=',';
                rows+="{\"missing\":true,\"id\":"+jsonString(id)+",\"path\":"+jsonString(path)+"}";
            }
            json(reply,"["+rows+"]");
        } else {
            const auto count=request.get_param_value_count("id");
            if (!count) missingFiles.clear();
            for (size_t i=0;i<count;++i) missingFiles.erase(request.get_param_value("id",i));
            json(reply,"{}");
        }
    };
    http.Get("/api/missing",missing);
    http.Delete("/api/missing",missing);
    auto writePlaylist=[&](const Request& request,Reply& reply) {
        if (request.get_header_value("x-nd-authorization")!="Bearer "+token) {reply.status=401;return;}
        const bool create=request.method=="POST";
        try {
            if (create && request.get_header_value("Content-Type")=="audio/x-mpegurl") {
                reply.status=201;
                reply.set_content(smart.importM3U(request.body),"audio/x-mpegurl");
                return;
            }
            json(reply,smart.save(create ? std::string{} : request.matches[1].str(),request.body));
        } catch (const std::exception& e) {reply.status=422;reply.set_content(e.what(),"text/plain");}
    };
    auto shareRequest=[&](const Request& request,Reply& reply) {
        if (request.get_header_value("x-nd-authorization")!="Bearer "+token) {reply.status=401;return;}
        if (!sharingEnabled) {reply.status=403;return;}
        if (request.path=="/api/share") {
            json(reply,shares.list(true,index(request,"_start",0),index(request,"_end",100)));
            return;
        }
        try {
            const auto result=shares.access(request.matches[1],request.method,request.body);
            if (result.empty()) reply.status=404;
            else json(reply,result);
        } catch (const std::exception&) {reply.status=422;}
    };
    http.Get("/api/share",shareRequest);
    http.Get(R"(/api/share/([^/]+))",shareRequest);
    http.Put(R"(/api/share/([^/]+))",shareRequest);
    http.Delete(R"(/api/share/([^/]+))",shareRequest);
    http.Post("/api/playlist",writePlaylist);
    auto playlistImage = [&](const Request& request,Reply& reply) {
        if (request.get_header_value("x-nd-authorization")!="Bearer "+token) {reply.status=401;return;}
        const bool upload=request.method=="POST";
        if (upload) {
            auto file=request.get_file_value("image");
            if (!(file.content.starts_with("GIF89a") || file.content.starts_with("GIF87a") ||
                  file.content.starts_with("\x89PNG\r\n\x1a\n") || file.content.starts_with("\xff\xd8\xff") ||
                  (file.content.size()>=12 && file.content.starts_with("RIFF") && file.content.compare(8,4,"WEBP")==0))) {
                reply.status=400;
                return;
            }
        }
        try {smart.artwork(request.matches[1],upload);json(reply,R"({"status":"ok"})");}
        catch (const std::exception&) {reply.status=404;}
    };
    http.Post(R"(/api/playlist/(smart-[a-zA-Z0-9]+)/image)",playlistImage);
    http.Delete(R"(/api/playlist/(smart-[a-zA-Z0-9]+)/image)",playlistImage);
    const char* trackRows = R"(/api/playlist/(smart-[a-zA-Z0-9]+)/tracks)";
    const char* trackRow = R"(/api/playlist/(smart-[a-zA-Z0-9]+)/tracks/([1-9][0-9]*))";
    auto editRows = [&](const Request& request,Reply& reply) {
        if (request.get_header_value("x-nd-authorization")!="Bearer "+token) {reply.status=401;return;}
        const std::string id = request.matches[1];
        const bool single = request.matches.size()==3;
        try {
            const int position = single ? std::stoi(request.matches[2]) : index(request,"id",0);
            if (request.method=="GET") {
                auto rows = smart.entries(id, single ? position-1 : index(request,"_start",0),
                                          single ? position : index(request,"_end",100), single);
                if (rows.empty()) reply.status=404;
                else json(reply,rows);
            } else {
                simdjson::dom::parser parser;
                const int target = request.method=="PUT" ? std::stoi(field(parser.parse(request.body).value(),"insert_before")) : 0;
                smart.editEntry(id,position,target);
                json(reply,"{\"id\":"+jsonString(std::to_string(position))+"}");
            }
        } catch (const std::exception&) {reply.status=404;}
    };
    http.Get(trackRows,editRows);
    http.Get(trackRow,editRows);
    http.Put(trackRow,editRows);
    http.Delete(trackRows,editRows);
    http.Delete(R"(/api/playlist/(smart-[a-zA-Z0-9]+))",[&](const Request& request,Reply& reply) {
        if (request.get_header_value("x-nd-authorization")!="Bearer "+token) {reply.status=401;return;}
        auto id=request.matches[1].str();
        if (smart.erase(id)) json(reply,"{}");
        else reply.status=404;
    });
    http.Post(R"(/api/playlist/([^/]+)/tracks)",[&](const Request& request,Reply& reply) {
        if (request.get_header_value("x-nd-authorization")!="Bearer "+token) {reply.status=401;return;}
        try {json(reply,"{\"added\":"+std::to_string(smart.append(request.matches[1],request.body))+"}");}
        catch (const std::exception&) {reply.status=403;}
    });
    http.Get(R"(/api/song/([^/]+)/playlists)",[&](const Request& request,Reply& reply) {
        if (request.get_header_value("x-nd-authorization")!="Bearer "+token) {reply.status=401;return;}
        const auto song=request.matches[1].str();
        auto lists=smart.containing(song);
        for (const auto& [name,collection]:catalog.music().collections) {
            if (!name.starts_with("playlist/")) continue;
            if (std::find(collection.members.begin(),collection.members.end(),ObjectKey{"song",song})!=collection.members.end())
                lists.push_back(catalog.object("playlist",name.substr(9)));
        }
        std::string body="[";
        for (const auto& playlist:lists) {
            if (body.size()>1) body+=',';
            body+=playlist;
        }
        json(reply,body+"]");
    });
    http.Put(R"(/api/playlist/(smart-[a-zA-Z0-9]+))",writePlaylist);
    http.Get(R"(/api/playlist/(smart-[a-zA-Z0-9]+))",[&](const Request& request,Reply& reply) {
        if (request.get_header_value("x-nd-authorization")!="Bearer "+token) {reply.status=401;return;}
        auto playlist=smart.get(request.matches[1],false);
        if (playlist.empty()) reply.status=404;
        else json(reply,playlist);
    });
    http.Get(R"(/api/(album|artist|playlist|song|pose|lastStream))",[&](const Request& request,Reply& reply) {
        if (request.get_header_value("x-nd-authorization")!="Bearer "+token) {reply.status=401;return;}
        std::string kind=request.matches[1];
        if (kind=="lastStream") {
            std::lock_guard lock(streamMutex);
            return json(reply,"{"+property("id",jsonString(lastStream))+"}");
        }
        if (kind=="pose") return json(reply,"{"+property("album",jsonString(catalog.pose("album")))+","+
            property("song",jsonString(catalog.pose("song")))+","+property("playlist",jsonString(catalog.pose("playlist")))+","+
            property("albums",std::to_string(catalog.total("album")))+","+property("filter",jsonString(catalog.pose("filter")))+","+
            property("albumWindows",catalog.pose("albumWindows"))+","+
            property("bentoSeek",catalog.pose("bentoSeek"))+","+property("winamp3Seek",catalog.pose("winamp3Seek"))+","+
            property("textWindows",catalog.pose("textWindows"))+","+
            property("albumQuery",jsonString(catalog.pose("albumQuery")))+","+property("albumMatches",std::to_string(catalog.total("album-search")))+","+
            property("favoriteAlbums",catalog.list("starred/album",0,INT_MAX))+","+
            property("queue",catalog.queue())+"}");
        int start=index(request,"_start",0),end=index(request,"_end",100),total=0;
        auto filter=param(request,kind=="song"?"title":kind=="playlist"?"q":"name");
        if (kind=="song" && lower(filter)==lower(catalog.pose("filter"))) { kind="filtered-tracks"; filter.clear(); }
        if (kind=="album" && lower(filter)==lower(catalog.pose("albumQuery"))) { kind="album-search"; filter.clear(); }
        if (kind=="artist" && param(request,"role")=="albumartist") kind="albumartist";
        const auto count=std::clamp(end-start,0,500);
        auto page=kind=="playlist" ? playlistPage(catalog,smart,start,count,filter,total) :
                                    catalog.list(kind,start,count,filter,&total);
        if (kind=="playlist" && !param(request,"id").empty()) {
            auto id=param(request,"id");
            auto record=smart.get(id,false);
            if (record.empty()) record=catalog.object(kind,id);
            total=record=="{}" ? 0 : 1;
            page=total ? "["+record+"]" : "[]";
        }
        reply.set_header("x-total-count",std::to_string(total)); json(reply,page);
    });
    auto authenticatedRest=[&](const Request& request,Reply& reply) {
        auto salt=param(request,"s");
        if (param(request,"u")!=user || salt.empty() || param(request,"t")!=tangerine::md5(password+salt))
            return subsonic(reply,"\"error\":{\"code\":40,\"message\":\"Wrong credentials\"}",false);
        if (request.matches[1].str().find("PlayQueue")!=std::string::npos) return savedQueue.handle(catalog,request,reply);
        if (gallery && request.matches[1]=="getInternetRadioStations") {
            // Display the saved station in the gallery. Playback tests use the loopback stream.
            return subsonic(reply,R"("internetRadioStations":{"internetRadioStation":[{
                "id":"3jqIEnlctgwg8Tsz6Lv7sI","name":"Old Skool Rave Tapes",
                "streamUrl":"https://azuracast.oldskoolravetapes.co.uk/public/old_skool_rave_tapes/playlist.pls",
                "homePageUrl":"https://oldskoolravetapes.co.uk"}]})");
        }
        rest(catalog,smart,jukebox,scanner,shares,accountIsAdmin,sharingEnabled,request,reply);
        if (request.matches[1]=="stream" && reply.status!=404) {
            std::lock_guard lock(streamMutex);
            lastStream=param(request,"id");
        }
    };
    http.Get("/station.wav",[](const Request& request,Reply& reply) {
        if (request.has_header("x-nd-authorization") || param(request,"quality")!="full" || param(request,"channel")!="1") {
            reply.status=403;
            return;
        }
        visualizationAudio(reply,33,"Signal & Sound");
    });
    http.Get(R"(/rest/([A-Za-z0-9]+)\.view)",authenticatedRest);
    http.Post(R"(/rest/(jukeboxControl|createShare|startScan|savePlayQueue|savePlayQueueByIndex)\.view)",authenticatedRest);
    if (checkNative) return checkNavidrome(http,loopback,user,password,token,jukebox.allowed,sharingEnabled,accountIsAdmin,
                                          catalog.music().playback,transcodingConfigured);
    int port=http.bind_to_any_port(loopback.address());
    if (port<=0) throw Error("Could not bind a loopback port.");
    std::cout<<port<<std::endl;
    if (!http.listen_after_bind()) throw Error("The loopback listener failed.");
}
} // namespace demo

// Exercise the same x86 catalog and stream adapters used by the WACUP plug-in.
static void checkStream(const std::string& origin,const std::string& user,const std::string& password) {
    tangerine::Server account;
    account.url=origin;
    account.user=user;
    account.password=password;
    tangerine::HttpClient http;
    account.softwareType=http.connect(account)->querySoftwareType();
    if (!account.isNavidrome()) throw demo::Error("Failed to identify the imposter as Navidrome.");
    auto server=http.connect(account);
    std::string title,id;
    if (!std::getline(std::cin,title) || !std::getline(std::cin,id) || title.empty() || id.empty())
        throw demo::Error("Expected a fixture track title and ID.");
    auto page=server->browse({tangerine::BrowseKind::tracks,{},{}},title,0);
    auto match=std::find_if(page.tracks.begin(),page.tracks.end(),[&](const auto& song) {
        return song.id==id && song.title==title;
    });
    if (match==page.tracks.end()) throw demo::Error("Track missing from authenticated catalog: "+title);
    const auto& track=*match;
    auto stream=server->stream(track,{}, {track.suffix});
    tangerine::Response response(http,stream.url,L"GET",L"");
    if (response.status!=200) throw demo::Error("Stream HTTP status "+std::to_string(response.status));
    char data[32768];
    std::string header;
    size_t bytes=0;
    while (DWORD count=response.read(data,sizeof(data))) {
        header.append(data,std::min<size_t>(count,44-header.size()));
        bytes+=count;
    }
    if (header.size()!=44 || header.compare(0,4,"RIFF") || header.compare(8,4,"WAVE") || header.compare(36,4,"data"))
        throw demo::Error("Expected the imposter's WAVE header.");
    uint32_t dataSize;
    std::memcpy(&dataSize,header.data()+40,sizeof(dataSize));
    if (!dataSize || bytes-44!=dataSize) throw demo::Error("Incomplete PCM stream.");
    std::cout<<track.id<<"\n"<<track.title<<" ("<<bytes<<" bytes)\n";
}

int wmain(int argc,wchar_t** argv) {
    try {
        if (argc==2 && (std::wstring_view(argv[1])==L"check-jump" || std::wstring_view(argv[1])==L"check-recovery-view" ||
                        std::wstring_view(argv[1])==L"check-layout")) {
            const std::wstring_view command = argv[1];
            demo::checkPlayerUI(command==L"check-jump" ? demo::LibraryCheck::jump :
                                command==L"check-layout" ? demo::LibraryCheck::layout : demo::LibraryCheck::recovery);
            return 0;
        }
        if ((argc==3 || argc==4) && std::wstring_view(argv[1])==L"future-library") {
            tangerine::Server account;
            if (argc==4) {
                account.name="Recovered music server";
                account.url=tangerine::utf8(argv[3]);
                if (!std::getline(std::cin,account.user) || !std::getline(std::cin,account.password))
                    throw tangerine::Error("Missing recovery fixture credentials.");
            }
            demo::makeFutureLibrary(argv[2],argc==4?&account:nullptr);
            return 0;
        }
        demo::Loopback loopback{argc==4 && std::wstring_view(argv[3])==L"--ipv6"};
        const bool gallery=argc==4 && std::wstring_view(argv[1])==L"refresh";
        if (argc!=3 && !loopback.ipv6 && !gallery) throw tangerine::Error("Expected a command, a database or port, and optionally --ipv6.");
        std::string user,password;
        if (!std::getline(std::cin,user) || !std::getline(std::cin,password) || user.empty() || password.empty())
            throw tangerine::Error("Missing credentials on standard input.");
        const std::wstring_view command(argv[1]);
        if (command==L"check-stream" || command==L"check-recovery") {
            const std::wstring port(argv[2]);
            if (port.empty() || port.find_first_not_of(L"0123456789")!=port.npos) throw demo::Error("Expected a loopback port.");
            auto origin=loopback.origin(std::stoul(port));
            if (command==L"check-stream") checkStream(origin,user,password);
            else demo::checkRecovery(origin,user,password);
        }
        else if (command==L"refresh") demo::exportLibrary(argv[2],user,password,gallery?argv[3]:L"");
        else if (command==L"serve" || command==L"serve-gallery" || command==L"serve-libraries" || command==L"serve-missing" ||
                 command==L"serve-users" || command==L"check-navidrome")
            demo::serve(argv[2],loopback,user,password,command==L"check-navidrome",command==L"serve-libraries",
                        command==L"serve-missing" || command==L"serve-users",command==L"serve-gallery");
        else throw tangerine::Error("Unknown imposter-navidrome command.");
        return 0;
    } catch (const std::exception& error) {
        std::cerr<<error.what()<<'\n';
        return 1;
    }
}
