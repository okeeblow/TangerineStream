#include <httplib.h>
#include "navidrome_checks.hpp"
#include "player_profile_fixture.hpp"
#include "user_access_fixture.hpp"
#include "demo.hpp"
#include "catalog/browse_sort.hpp"
#include "catalog/collection.hpp"
#include "catalog/sync.hpp"
#include "catalog/collection.hpp"
#include "storage/store.hpp"
#include <chrono>
#include <condition_variable>
#include <deque>
#include <thread>

namespace demo {
namespace {
using namespace std::chrono_literals;
using namespace tangerine;
using Counts = std::map<std::string,int>;
using Handler = httplib::Server::HandlerResponse;
const BrowseLocation tracks{BrowseKind::tracks,{},{}};

// The native API can return zero numeric fields alongside the original Track text.
constexpr char discOrderSongs[] = R"([
    {"albumId":"disc-order","id":"mapped","trackNumber":0,"discNumber":0,"tags":{"track":["2-6"]}},
    {"albumId":"disc-order","id":"ten","track":"1-10"},
    {"albumId":"disc-order","id":"six","track":"01-06"},
    {"albumId":"disc-order","id":"totals","track":"7/12","discNumber":"2/2"},
    {"albumId":"disc-order","id":"explicit","trackNumber":"1-2","discNumber":2},
    {"albumId":"disc-order","id":"no-disc","track":9},
    {"albumId":"disc-order","id":"malformed","track":"2-6oops"},
    {"albumId":"disc-order","id":"overflow","track":"2147483648"},
    {"albumId":"disc-order","id":"max","track":2147483647},
    {"albumId":"disc-order","id":"unsplit","track":206},
    {"albumId":"disc-order","id":"vinyl-b1","track":"b1","discNumber":2},
    {"albumId":"disc-order","id":"vinyl-a10","trackNumber":10,"tags":{"track":["A10"]},"discNumber":2},
    {"albumId":"disc-order","id":"vinyl-a2","track":"A02","discNumber":2},
    {"albumId":"disc-order","id":"vinyl-a1","track":"A1","discNumber":2}
])";

void require(bool ok,const char* message) {
    if (!ok) throw Error(message);
}
template<class Predicate>
void until(const char* condition,Predicate ready) {
    auto deadline=std::chrono::steady_clock::now()+12s;
    while (!ready()) {
        if (std::chrono::steady_clock::now()>=deadline) throw Error(std::string("Timed out waiting for ")+condition);
        std::this_thread::sleep_for(20ms);
    }
}

// Overlay a small mutable collection on the normal imposter. All mutations are
// driven in-process by the test. The HTTP side only exposes player endpoints.
struct EventsFixture {
    std::mutex mutex;
    std::condition_variable wake;
    std::deque<std::string> frames;
    std::map<std::string,std::string> songs{{"a","Original title"},{"b","Control title"}};
    std::map<std::string,std::string> names{{"album","Album"},{"artist","Artist"},{"playlist","Playlist"}};
    std::string sessionWriter;
    std::string imported="2025-01-01T00:00:00Z";
    std::string mixEntries=R"([{"id":"b","title":"Second"},{"id":"a","title":"First"}])";
    Counts calls;
    std::string brokenId, wrongId, eventType="text/event-stream";
    int eventStatus=200, songStatus=200;
    bool expired=false, stopping=false, overlay=true;
    bool legacyQueue=false;
    bool multiLibrary=false, foldersFail=false;
    MusicLibraries grants{{"1","Music & records"},{"2","Concert recordings"}};
    Handler libraryRequest(const httplib::Request& request, httplib::Response& reply) {
        auto envelope=[&](const std::string& data) {
            reply.set_content("{\"subsonic-response\":{\"status\":\"ok\","+data+"}}","application/json");
        };
        const auto& path=request.path;
        const auto folder=request.get_param_value("musicFolderId");
        const auto album=request.get_param_value("album_id");
        const auto id=request.get_param_value("id");
        std::string rows;
        for (const auto& [key,name]:grants) {
            if ((!folder.empty() && key!=folder) || (!album.empty() && key!=album)) continue;
            std::string object;
            if (path=="/rest/getMusicFolders.view")
                object="{\"id\":"+key+",\"name\":"+jsonString(name)+"}";
            else if (path=="/api/song" || path=="/rest/getPlaylist.view")
                object="{\"id\":\"t"+key+"\",\"title\":\"Recording "+key+"\",\"albumId\":"+jsonString(key)+
                    ",\"album\":\"Record\",\"artistId\":\"shared\",\"artist\":\"Artist\",\"libraryId\":"+key+"}";
            else if (path=="/api/album" || path=="/rest/getAlbumList2.view") {
                if (!id.empty() && id!=key) continue;
                object="{\"id\":"+jsonString(key)+",\"name\":\"Record\",\"songCount\":1,\"libraryId\":"+key+
                    ",\"importedAt\":\"2026-01-02T00:00:00Z\"}";
            } else return Handler::Unhandled;
            if (key=="2" && (path=="/api/song" || path=="/api/album"))
                object.insert(object.size()-1,R"(,"tags":{"venue":["Live room"]})");
            if (!rows.empty()) rows+=",";
            rows+=object;
        }
        if (path=="/rest/getMusicFolders.view") {
            if (foldersFail) reply.status=503;
            else envelope("\"musicFolders\":{\"musicFolder\":["+rows+"]}");
        } else if (path=="/rest/getAlbumList2.view") envelope("\"albumList2\":{\"album\":["+rows+"]}");
        else if (path=="/rest/getPlaylist.view") envelope("\"playlist\":{\"entry\":["+rows+"]}");
        else if (path=="/api/song" || path=="/api/album") reply.set_content("["+rows+"]","application/json");
        else return Handler::Unhandled;
        return Handler::Handled;
    }
    void send(std::string frame) {
        std::lock_guard lock(mutex);
        frames.push_back(std::move(frame));
        wake.notify_all();
    }
    Counts counts() {
        std::lock_guard lock(mutex);
        return calls;
    }
    Handler handle(const httplib::Request& request,httplib::Response& reply,const std::string& token,
                   const std::string& user,const std::string& password) {
        std::lock_guard lock(mutex);
        if (legacyQueue && request.path=="/rest/getOpenSubsonicExtensions.view") {
            reply.set_content(R"({"subsonic-response":{"status":"ok","openSubsonicExtensions":[]}})","application/json");
            return Handler::Handled;
        }
        if (!overlay) return Handler::Unhandled;
        const auto& path=request.path;
        if (multiLibrary && path.rfind("/rest/",0)==0) {
            auto handled=libraryRequest(request,reply);
            if (handled==Handler::Handled) return handled;
        }
        if (path=="/auth/login") ++calls["login"];
        if (path=="/api/missing") return Handler::Unhandled;
        if (path=="/rest/search3.view") ++calls["subsonic search"];
        const auto id=request.get_param_value("id");
        if (path=="/rest/getPlaylist.view") {
            ++calls[path+"/"+id];
            if (id=="mix" && request.get_param_value("u")==user &&
                request.get_param_value("t")==md5(password+request.get_param_value("s"))) {
                reply.set_content(R"({"subsonic-response":{"status":"ok","playlist":{"id":"mix","entry":)"+
                    mixEntries+"}}}","application/json");
                return Handler::Handled;
            }
        }
        if (path.rfind("/api/",0)!=0) return Handler::Unhandled;
        if (request.get_header_value("x-nd-authorization")!="Bearer "+token) {
            reply.status=401;
            return Handler::Handled;
        }
        if (multiLibrary && (path=="/api/album" || path=="/api/song")) return libraryRequest(request,reply);
        if (path=="/api/events") {
            const auto generation=++calls["events"];
            reply.status=eventStatus;
            if (eventStatus!=200) return Handler::Handled;
            if (eventType!="text/event-stream") reply.set_content("wrong type",eventType);
            else reply.set_chunked_content_provider(eventType,[this,generation](size_t offset,httplib::DataSink& sink) {
                std::string frame;
                if (!offset) frame="event: serverStart\r\ndata: {}\r\n\r\n";
                else {
                    std::unique_lock lock(mutex);
                    wake.wait_for(lock,200ms,[&] {return stopping || !frames.empty();});
                    if (stopping || calls["events"]!=generation) {sink.done();return true;}
                    if (frames.empty()) frame=": heartbeat\n\n";
                    else {frame=std::move(frames.front());frames.pop_front();}
                }
                if (frame.empty()) {sink.done();return true;}
                return sink.write(frame.data(),frame.size());
            });
            return Handler::Handled;
        }
        const auto album=request.get_param_value("album_id");
        ++calls[path+(id.empty()?"":"/"+id)+(album.empty()?"":"/album/"+album)];
        auto entity=names.find(path.substr(5));
        if (path=="/api/playlist") {
            std::string rows;
            if (id.empty() || id=="playlist")
                rows=R"({"id":"playlist","rules":null,"name":)"+jsonString(names.at("playlist"))+"}";
            if (id.empty() || id=="mix") {
                if (!rows.empty()) rows+=',';
                rows+=R"({"id":"mix","name":"Recent listens","songCount":2,"rules":{"all":[{"gt":{"playCount":0}}],"sort":"-lastPlayed"}})";
            }
            reply.set_content("["+rows+"]","application/json");
        } else if (path=="/api/album" && id=="metadata") {
            reply.set_content(R"([{"id":"metadata","name":"Singles","artist":"Various Artists","tags":{"pressing":["Blue Vinyl"]}}])","application/json");
        } else if (entity!=names.end()) {
            const bool found=id.empty() || id==entity->first;
            reply.set_header("x-total-count",found?"1":"0");
            reply.set_content(found?"[{\"id\":"+jsonString(entity->first)+",\"name\":"+jsonString(entity->second)+
                ",\"importedAt\":"+jsonString(imported)+"}]":"[]","application/json");
        } else if (path=="/api/song") {
            if (album=="hundreds") {
                reply.set_content(R"([
                    {"albumId":"hundreds","id":"201","title":"201","trackNumber":201,"path":"CD1/First.flac"},
                    {"albumId":"hundreds","id":"106","title":"106","track":"106"},
                    {"albumId":"hundreds","id":"110","title":"110","tags":{"track":["110"]}},
                    {"albumId":"hundreds","id":"101","title":"101","trackNumber":101},
                    {"albumId":"hundreds","id":"210","title":"210","track":210}
                ])","application/json");
                return Handler::Handled;
            }
            if (album=="metadata") {
                reply.set_content(metadataSongs,"application/json");
                return Handler::Handled;
            }
            if (album=="disc-order") {
                reply.set_content(discOrderSongs,"application/json");
                return Handler::Handled;
            }
            if (expired) {expired=false;reply.status=401;return Handler::Handled;}
            if (songStatus!=200) {reply.status=songStatus;return Handler::Handled;}
            if (!id.empty() && id==brokenId) {reply.set_content("{}","application/json");return Handler::Handled;}
            std::string rows="[";
            for (const auto& [key,title]:songs) {
                if (!id.empty() && (id==wrongId ? key!="b" : key!=id)) continue;
                if (rows.size()>1) rows+=',';
                rows+="{\"id\":"+jsonString(key)+",\"title\":"+jsonString(title)+",\"albumId\":\"album\"";
                if (key=="a" && !sessionWriter.empty())
                    rows+=",\"missing\":true,\"tags\":{\"session writer\":["+jsonString(sessionWriter)+"]}";
                rows+="}";
            }
            reply.set_content(rows+"]","application/json");
        } else return Handler::Unhandled;
        return Handler::Handled;
    }
};

std::map<std::string,std::string> savedSongs(Store& store,Id account) {
    std::map<std::string,std::string> saved;
    for (auto& song:store.browseList(account,tracks,{}).tracks) saved.emplace(song.id,song.title);
    return saved;
}

void checkDiscOrder(HttpClient& http, Server account) {
    const BrowseLocation album{BrowseKind::albumTracks,"disc-order",{}};
    const auto profile=std::filesystem::temp_directory_path()/("DiscOrder-"+randomHex());
    {
        Store cache(profile);
        std::vector<Server> accounts{account};
        accounts.front().id=0;
        cache.saveProfiles(accounts,128,false);
        account=accounts.front();
        auto page=http.connect(account)->albumSongs(album.id,0);
        cache.rememberPage(account.id,album,true,0,page);
    }
    Store reopened(profile);
    auto songs=reopened.browseList(account.id,album,{}).tracks;
    auto ids=[&] {
        std::string result;
        for (const auto& track : songs) result+=track.id+" ";
        return result;
    };
    const std::string firstDisc="six no-disc ten unsplit max malformed overflow ";
    const std::string vinyl="vinyl-a1 vinyl-a2 vinyl-a10 vinyl-b1 ";
    const std::string secondDisc="explicit mapped totals "+vinyl;
    require(ids()==firstDisc+secondDisc,"Cached album lost disc or track order");
    require(songs.front().discNumber==1 && songs.front().trackNumber==6 &&
            songs[1].discNumber==0 && songs[1].trackNumber==9,
            "Combined tags or untagged disc numbers changed in the cache");
    const auto disc=defaultSort(BrowseKind::albumTracks);
    sortRows(songs,disc,true);
    require(ids()==secondDisc+firstDisc,"Reversing Disc changed track order within a disc");
    sortRows(songs,disc,false);
    require(ids()==firstDisc+secondDisc,"Disc did not sort by track number within each disc");
    songs.erase(songs.begin(),songs.end()-4);
    require(browseField(songs[1],"track")=="A02" && browseField(songs[3],"track")=="b1",
            "Vinyl side, case, or zero padding was lost in the Track column");
    const auto trackOrder=savedSort(BrowseKind::tracks,"+track",disc);
    sortRows(songs,trackOrder,true);
    require(ids()=="vinyl-b1 vinyl-a10 vinyl-a2 vinyl-a1 ","Descending Track order lost a vinyl side");
    sortRows(songs,trackOrder,false);
    require(ids()==vinyl,"Track did not sort numerically within each vinyl side");
    std::cout<<"PASS vinyl Track labels and side order after reopening the cache"<<std::endl;
    std::cout<<"PASS numeric Disc and Track order from the server and the reopened catalog"<<std::endl;
}

void checkCatalog(EventsFixture& fixture,Store& store,HttpClient& http,Id id,std::atomic_bool& sharingEnabled) {
    CatalogSync sync(store,http);
    auto cached=[&] {return savedSongs(store,id);};
    until("the initial native catalog and event subscription",[&] {
        return cached()==fixture.songs && fixture.counts()["events"]==1 && !sync.state(id,tracks).pending;
    });
    // An existing catalog has current album timestamps but predates the missing flag.
    {
        Database db(store.databasePath(),SQLITE_OPEN_READWRITE);
        db.exec("PRAGMA busy_timeout=5000");
        db.exec("UPDATE catalog_lists SET metadata_revision=1");
        std::lock_guard lock(fixture.mutex);
        fixture.sessionWriter="First credit";
    }
    auto reads=fixture.counts()["/api/song"];
    sync.request(id,tracks);
    until("the tag index on an existing catalog",[&] {
        auto page=store.browseList(id,tracks,{});
        return std::any_of(page.tracks.begin(),page.tracks.end(),[](const Track& t) {
            return t.metadata.missing && browseField(t,"tag:session writer")=="First credit";
        });
    });
    require(fixture.counts()["/api/song"]==reads+1,"Updating a pre-tag catalog fetched the song list more than once");
    std::cout<<"PASS custom tags added to an existing catalog with unchanged album timestamps"<<std::endl;
    auto before=fixture.counts();
    {
        std::lock_guard lock(fixture.mutex);
        fixture.sessionWriter.clear();
        fixture.songs["a"]="Renamed title";
        fixture.songs["c"]="Added title";
    }
    fixture.send("event: keepAlive\ndata: {}\n\nevent: refreshResource\r\ndata: {\"song\":\r\n");
    fixture.send("data: [\"a\",\"a\",\"c\"]}\r\n\r\n");
    until("the two requested songs to be published",[&] {return cached()==fixture.songs;});
    {
        std::lock_guard lock(fixture.mutex);
        fixture.songs.erase("a");
    }
    fixture.send("event: refreshResource\ndata: {\"song\":[\"a\"]}\n\n");
    until("deletion of the requested song",[&] {return cached()==fixture.songs;});
    auto after=fixture.counts();
    require(after["/api/song/a"]-before["/api/song/a"]==2 && after["/api/song/c"]-before["/api/song/c"]==1 &&
            after["/api/song/b"]==before["/api/song/b"] && after["/api/song"]==before["/api/song"] &&
            after["/api/album"]==before["/api/album"] && after["subsonic search"]==before["subsonic search"],
            "Partial events requested the wrong IDs or enumerated the collection");
    CustomTagFields fields;
    store.browseList(id,tracks,{},nullptr,&fields);
    require(!fields.tracks.count("session writer"),"An incremental update kept a removed custom tag");
    std::cout<<"PASS Navidrome partial update: rename, add, delete; 3 ID lookups, 0 collection reads; control song preserved"<<std::endl;

    auto original=cached();
    {
        std::lock_guard lock(fixture.mutex);
        fixture.songs["b"]="After retry";
        fixture.brokenId="c";
    }
    fixture.send("event: refreshResource\ndata: {\"song\":[\"b\",\"c\"]}\n\n");
    until("a failed second object",[&] {return !sync.state(id,tracks).error.empty();});
    require(cached()==original,"A failed partial update published half its batch");
    {
        std::lock_guard lock(fixture.mutex);
        fixture.brokenId.clear();
        fixture.expired=true;
    }
    fixture.send("event: refreshResource\ndata: {\"song\":[\"c\"]}\n\n");
    until("retry of both objects after reauthentication",[&] {return cached()==fixture.songs && sync.state(id,tracks).error.empty();});
    require(fixture.counts()["login"]>after["login"],"Expired bearer token never caused a new login");
    std::cout<<"PASS Navidrome partial update: failed batch retained old rows; 401 renewed login and retried pending IDs"<<std::endl;

    before=fixture.counts();
    {
        std::lock_guard lock(fixture.mutex);
        fixture.songs["c"]="Reconciled";
        fixture.wrongId="c";
    }
    fixture.send("event: refreshResource\ndata: {\"song\":[\"c\"]}\n\n");
    until("reconciliation after an incorrect ID filter",[&] {return cached()==fixture.songs;});
    require(fixture.counts()["/api/song"]==before["/api/song"]+1,"Invalid ID response did not reconcile the collection");
    fixture.send("event: refreshResource\ndata: not-json\n\n");
    until("reconnection after malformed JSON",[&] {return fixture.counts()["events"]>before["events"];});
    {
        std::lock_guard lock(fixture.mutex);
        fixture.wrongId.clear();
        fixture.songs["c"]="After reconnect";
    }
    fixture.send("event: refreshResource\ndata: {\"song\":[\"c\"]}\n\n");
    until("a partial update after reconnect",[&] {return cached()==fixture.songs;});
    std::cout<<"PASS Navidrome wrong-ID reconciliation and partial update after malformed-event reconnect"<<std::endl;

    before=fixture.counts();
    {
        std::lock_guard lock(fixture.mutex);
        for (auto& entry:fixture.names) entry.second+=" renamed";
    }
    fixture.send("event: refreshResource\ndata: {\"album\":[\"album\"],\"artist\":[\"artist\"],\"playlist\":[\"playlist\"]}\n\n");
    auto renamed=[&](BrowseKind kind,const char* name) {
        auto page=store.browseList(id,{kind,{},{}},{});
        return std::any_of(page.items.begin(),page.items.end(),[&](const LibraryItem& item) {
            return item.target.id==name && item.target.title==fixture.names.at(name);
        });
    };
    until("album, artist, album artist and playlist names in the cache",[&] {
        return renamed(BrowseKind::albums,"album") && renamed(BrowseKind::artists,"artist") &&
               renamed(BrowseKind::albumArtists,"artist") && renamed(BrowseKind::playlists,"playlist");
    });
    after=fixture.counts();
    for (const std::string name:{"album","artist","playlist"}) {
        const auto path="/api/"+name;
        require(after[path]==before[path] && after[path+"/"+name]-before[path+"/"+name]==(name=="artist"?2:1),
                "Mixed notification did not fetch only the named resources");
    }
    before=after;
    {
        std::lock_guard lock(fixture.mutex);
        fixture.imported="2025-01-02T00:00:00Z";
        fixture.songs["b"]="Wildcard update";
    }
    fixture.send("event: refreshResource\ndata: {\"song\":[\"*\"]}\n\n");
    until("the changed album's songs after a wildcard",[&] {return cached()==fixture.songs;});
    after=fixture.counts();
    require(after["/api/song"]==before["/api/song"] && after["/api/song/album/album"]>before["/api/song/album/album"] &&
            after["/api/album"]>before["/api/album"],"Wildcard did not reconcile through the versioned album index");
    std::cout<<"PASS Navidrome mixed resource IDs and wildcard reconciliation using the changed album's track list"<<std::endl;

    const BrowseLocation playlists{BrowseKind::playlists,{},{}}, mix{BrowseKind::playlistTracks,"mix",{},id};
    const BrowseLocation ordinary{BrowseKind::playlistTracks,"playlist",{},id};
    require(store.playlistRefreshOnAccess(id,mix) && !store.playlistRefreshOnAccess(id,ordinary),
            "The native playlist catalog lost its smart or ordinary type");
    auto trackIds=[](const std::vector<Track>& rows) {
        std::vector<std::string> ids;
        for (const auto& row:rows) ids.push_back(row.id);
        return ids;
    };
    auto waitForMix=[&](std::vector<std::string> expected) {
        until("the smart playlist in server order",[&] {
            return !sync.state(id,mix).pending && trackIds(store.browseList(id,mix,{}).tracks)==expected;
        });
    };
    sync.request(id,mix);
    waitForMix({"b","a"});
    sync.request(id,playlists);
    {
        std::lock_guard lock(fixture.mutex);
        fixture.mixEntries=R"([{"id":"c"},{"id":"b"}])";
    }
    sync.request(id,mix);
    waitForMix({"c","b"});
    {
        std::lock_guard lock(fixture.mutex);
        fixture.mixEntries=R"([{"id":"c"},{"id":"a"}])";
    }
    auto resolve=[&] {return trackIds(resolveCollectionTracks(store,http,mix,OfflineTracks::all));};
    const std::vector<std::string> current{"c","a"};
    require(resolve()==current,"Queuing a smart playlist reused stale membership");
    store.setOfflineMode(true);
    auto calls=fixture.counts();
    require(resolve()==current && fixture.counts()["/rest/getPlaylist.view/mix"]==calls["/rest/getPlaylist.view/mix"],
            "Offline smart playlist access did not use the saved order");
    store.setOfflineMode(false);
    {
        std::lock_guard lock(fixture.mutex);
        fixture.mixEntries="[]";
    }
    require(resolve().empty() && store.browseList(id,mix,{}).tracks.empty(),
            "Tracks survived an empty smart playlist evaluation");
    std::cout<<"PASS Navidrome smart playlist reopen, direct queue, offline order, and empty results"<<std::endl;
    const auto account=store.server(id);
    require(sync.sharingEnabled(account),"The catalog did not advertise sharing");
    for (bool enabled:{false,true}) {
        sharingEnabled=enabled;
        fixture.send("event: refreshResource\ndata: {\"user\":[\"*\"]}\n\n");
        until("the updated sharing permission",[&] {return sync.sharingEnabled(account)==enabled;});
    }
}

void checkLibraries(EventsFixture& fixture,HttpClient& http,Server account) {
    const auto profile=std::filesystem::temp_directory_path()/("MusicLibraries-"+randomHex());
    const BrowseLocation second{BrowseKind::tracks,{},{},0,"2"};
    Id key=0;
    {
        std::lock_guard lock(fixture.mutex);
        fixture.multiLibrary=true;
        fixture.frames.clear();
    }
    {
        Store store(profile);
        account.id=0;
        std::vector<Server> accounts{account};
        store.saveProfiles(accounts,128,false);
        account=store.server(accounts.front().id);
        store.rememberServerSoftware(account,"navidrome");
        account=store.server(account.id);
        CatalogSync sync(store,http);
        auto first=second;
        first.library="1";
        until("both libraries indexed",[&] {
            return store.servers().front().libraries.size()==2 && store.browseList(account.id,tracks,{}).tracks.size()==2;
        });
        auto rows=store.browseList(account.id,second,{}).tracks;
        require(rows.size()==1 && rows[0].id=="t2","Track scope crossed library boundaries");
        key=rows[0].key;
        auto albums=first;
        albums.kind=BrowseKind::albums;
        auto records=store.browseList(account.id,albums,{}).items;
        require(records.size()==1 && records[0].target.id=="1","Same-titled albums crossed library boundaries");
        CustomTagFields mainFields, concertFields;
        auto mainLibrary=second;
        mainLibrary.library="1";
        store.browseList(account.id,mainLibrary,{},nullptr,&mainFields);
        store.browseList(account.id,second,{},nullptr,&concertFields);
        require(!mainFields.tracks.count("venue") && !mainFields.albums.count("venue") &&
                concertFields.tracks.count("venue") && concertFields.albums.count("venue"),
                "The tag picker mixed fields from two music libraries");
        BrowseLocation list{BrowseKind::playlistTracks,"playlist",{},account.id,"2"};
        auto queue=resolveCollectionTracks(store,http,list,OfflineTracks::all);
        require(queue.size()==1 && queue[0].key==key,"Mixed-library playlist lost its scope during collection playback");
        auto accessEvent=[&]{fixture.send("event: refreshResource\ndata: {\"user\":[\"listener\"]}\n\n");};
        {
            std::lock_guard lock(fixture.mutex);
            fixture.foldersFail=true;
        }
        accessEvent();
        until("a failed permissions request",[&]{return !sync.state(account.id,{BrowseKind::folders,{},{}}).error.empty();});
        require(store.track(key).key==key && store.servers().front().libraries.size()==2,
                "Connection failure revoked access");
        {
            std::lock_guard lock(fixture.mutex);
            fixture.foldersFail=false;
            fixture.grants.erase("2");
            fixture.grants["1"]="Main collection";
        }
        accessEvent();
        until("library removal and rename",[&] {return store.servers().front().libraries==MusicLibraries{{"1","Main collection"}};});
        require(!store.track(key).key && store.browseList(account.id,second,{}).tracks.empty() &&
                store.browseList(account.id,tracks,{}).tracks.size()==1,"Revoked tracks are still playable or searchable");
        CustomTagFields remainingFields;
        store.browseList(account.id,tracks,{},nullptr,&remainingFields);
        require(!remainingFields.tracks.count("venue") && !remainingFields.albums.count("venue"),
                "A revoked library still supplied custom fields");
        store.expireLibraries(nowMs()+metadataRecheckInterval.count()-60000);
        {
            std::lock_guard lock(fixture.mutex);
            fixture.grants["2"]="Concert recordings";
        }
        accessEvent();
        until("reinstated library with its original track key",[&]{return store.track(key).key==key;});
        {
            std::lock_guard lock(fixture.mutex);
            fixture.grants.clear();
        }
        accessEvent();
        until("revocation of all libraries",[&]{return store.servers().front().libraries.empty();});
        require(store.browseList(account.id,tracks,{}).tracks.empty(),"An empty grant list exposed cached songs");
    }
    {
        Store reopened(profile);
        require(!reopened.track(key).key,"Restart exposed a revoked track");
        reopened.expireLibraries(nowMs()+metadataRecheckInterval.count()+1);
        Database db(reopened.databasePath(),SQLITE_OPEN_READONLY);
        require(!Query(db,"SELECT 1 FROM tracks WHERE key=?").bind(key).next() &&
                !Query(db,"SELECT 1 FROM server_libraries").next(),"Expired library rows survived cleanup");
    }
    {
        std::lock_guard lock(fixture.mutex);
        fixture.multiLibrary=false;
    }
    std::cout<<"PASS Navidrome library scope, failed discovery, permission changes, cached reinstatement, and expiry"<<std::endl;
}

void checkFailures(EventsFixture& fixture,Store& store,HttpClient& http,Server account) {
    auto api=http.connect(account);
    auto stop=CreateEventW(nullptr,TRUE,FALSE,nullptr);
    require(stop!=nullptr,"Cannot create event cancellation handle");
    std::unique_ptr<void,decltype(&CloseHandle)> handle(stop,CloseHandle);
    auto rejectEvent=[](const ResourceChanges&) {throw Error("Unexpected notification");};
    for (int status:{403,404,405,501,401,500}) {
        {std::lock_guard lock(fixture.mutex);fixture.eventStatus=status;}
        bool unavailable=false,transient=false;
        try {unavailable=!api->listenForChanges(stop,rejectEvent);}
        catch (const ConnectionError&) {transient=true;}
        require((status==401 || status==500)?transient:unavailable,"Incorrect event failure classification");
    }
    {
        std::lock_guard lock(fixture.mutex);
        fixture.eventStatus=200;
        fixture.eventType="text/html";
        fixture.songStatus=403;
    }
    require(!api->listenForChanges(stop,rejectEvent),"HTML accepted as an event stream");
    auto before=fixture.counts();
    require(!api->browse(tracks,{},0).tracks.empty() && fixture.counts()["subsonic search"]==before["subsonic search"]+1,
            "Denied native song API did not fall back to authenticated OpenSubsonic");
    auto bad=account;
    bad.password+="invalid";
    require(!http.connect(bad)->listenForChanges(stop,rejectEvent),"Invalid native credentials were accepted");
    {
        CatalogSync sync(store,http);
        until("the unsupported event retry date",[&] {
            return store.server(account.id).nextEventCheckMs>nowMs()+metadataRecheckInterval.count()-60000;
        });
    }
    std::cout<<"PASS Navidrome event HTTP errors, invalid credentials, wrong content type, persisted retry, and OpenSubsonic fallback"<<std::endl;
}

void checkJukebox(ServerApi& api, std::atomic_bool& allowed, const std::vector<std::string>& songs) {
    const auto& first = songs.at(0);
    const auto& second = songs.at(1);
    require(api.hasJukeboxRole() && api.jukeboxQueue().entries.empty(), "Expected an empty jukebox");
    api.addToJukebox({second,first,second});
    auto queue = api.jukeboxQueue();
    require(!queue.playing && queue.entries.size()==3 && queue.entries[0].id==second &&
            queue.entries[1].id==first && queue.entries[2].id==second, "Queue order or duplicate IDs changed");
    api.skipJukebox(1);
    api.playJukebox(true);
    api.setJukeboxVolume(37);
    api.addToJukebox({first});
    queue = api.jukeboxQueue();
    require(queue.playing && queue.currentIndex==1 && queue.volumePercent==37 && queue.entries.size()==4,
            "Appending interrupted playback or changed the volume");
    allowed = false;
    require(!api.hasJukeboxRole(), "Disabled jukebox still advertised permission");
    bool denied = false;
    try { api.removeFromJukebox(0); } catch (const Error&) { denied = true; }
    allowed = true;
    require(denied && api.jukeboxQueue().entries.size()==4, "Revoked permission allowed a queue edit");
    api.playJukebox(false);
    api.removeFromJukebox(0);
    queue = api.jukeboxQueue();
    require(!queue.playing && queue.entries.size()==3 && queue.entries[0].id==first, "Pause or removal failed");
    const auto page=api.browse(tracks,{},0);
    std::vector<std::string> ids;
    for (const auto& song : page.tracks) ids.push_back(song.id);
    api.addToJukebox(ids);
    queue=api.jukeboxQueue();
    require(queue.entries.size()==3+ids.size() &&
            std::equal(ids.begin(),ids.end(),queue.entries.begin()+3,
                [](const std::string& id,const Track& song) {return id==song.id;}),
            "The jukebox could not queue a full page of library IDs in order");
    std::cout<<"PASS shared jukebox queue, duplicate songs, transport, volume, and revoked access"<<std::endl;
}

void checkPlaylistEditor(HttpClient& http,const Server& account,const std::vector<std::string>& songs) {
    const auto mix=parseSmartPlaylistFile(R"({
        // A missing name uses the filename.
        "public": true, "comment": "https://example.invalid/a/*b*/",
        "all": [/* exact title */ {"is": {"title": "Sim Broadway"}}],
        "sort": "title", "limit": 1
    })","Fixture mix");
    require(mix.name=="Fixture mix" && mix.publicPlaylist && mix.comment=="https://example.invalid/a/*b*/",
            "Loading .nsp metadata or comments changed the playlist");
    auto api=http.connect(account);
    const auto saved=api->saveSmartPlaylist({},mix);
    const auto lists=api->browse({BrowseKind::playlists,{},{}},mix.name,0);
    require(lists.items.size()==1 && lists.items.front().target.title==mix.name &&
            lists.items.front().subtitle=="Smart playlist","Could not find the newly saved smart playlist");
    const auto target=lists.items.front().target;
    require(target.id==saved,"Creation confirmed a different playlist");
    auto read=api->smartPlaylist(target.id);
    require(read.name==mix.name && read.publicPlaylist && read.comment==mix.comment && read.rules==mix.rules,
            "The native API lost smart playlist rules or metadata on save");
    auto page=api->browse(target,{},0);
    require(page.tracks.size()==1 && page.tracks.front().title=="Sim Broadway","Imported rules selected the wrong track");
    read.name="Revised fixture mix";
    read.rules=R"({"any":[{"contains":{"title":"missing title test 441701"}}]})";
    require(api->saveSmartPlaylist(target.id,read)==target.id,"Editing confirmed a different playlist");
    require(api->smartPlaylist(target.id).name==read.name && api->browse(target,{},0).tracks.empty(),
            "Editing the rules did not change the existing smart playlist");
    read.rules=R"({"sort":"title"})";
    bool rejected=false;
    try { api->saveSmartPlaylist(target.id,read); }
    catch (const Error&) {rejected=true;}
    require(rejected && api->smartPlaylist(target.id).rules.find("missing title test")!=std::string::npos,
            "Invalid rules replaced the saved playlist");
    std::cout<<"PASS .nsp import, native playlist creation, rule evaluation, editing, and validation"<<std::endl;

    const auto ordinary=api->browse({BrowseKind::playlists,{},{}},"Burnout 3",0);
    require(ordinary.items.size()==1,"Missing ordinary M3U8 fixture");
    const auto list=ordinary.items.front().target;
    auto ids=[&] {
        std::vector<std::string> result;
        for (const auto& t:api->browse(list,{},0).tracks) result.push_back(t.id);
        return result;
    };
    const auto tracks=ids();
    require(!tracks.empty(),"Missing M3U8 tracks");
    for (bool visible:{true,false}) {
        api->setPlaylistPublic(list.id,visible);
        const auto header=api->changedObject(BrowseKind::playlists,list.id);
        require(header.items.size()==1 && header.items.front().target.title==list.title &&
                header.items.front().metadata.tags.at("playlistPublic")==(visible ? "1" : "0") && ids()==tracks,
                "The playlist visibility or contents did not survive a fresh read");
    }
    std::cout<<"PASS private and public visibility on an ordinary playlist, including track order"<<std::endl;
    Response login(http,account.url+"/auth/login",L"POST",L"Content-Type: application/json\r\n",
                   navidromeLoginBody(account.user,account.password));
    simdjson::dom::parser parser;
    const auto token=field(parser.parse(login.text()).value(),"token");
    Response create(http,account.url+"/api/playlist",L"POST",L"Content-Type: application/json\r\nx-nd-authorization: Bearer "+
                    wide(token)+L"\r\n",R"({"name":"Fixture requests & repeats","rules":null})");
    auto destination=field(parser.parse(create.text()).value(),"id");
    auto choices=api->editablePlaylists();
    require(choices.size()==1 && choices.front().id==destination,"Playlist chooser offered an unowned or smart destination");
    const auto first=songs.at(0),second=songs.at(1);
    auto memberCount=[&](const std::string& song) {
        const auto matches=api->playlistsContaining(song);
        return std::count_if(matches.begin(),matches.end(),[&](const auto& p){return p.id==destination;});
    };
    require(memberCount(first)==0 && api->appendPlaylistTracks(destination,{first,second,first})==3 &&
            memberCount(first)==1,"Appending tracks did not update membership or deduplicate matching playlists");
    const auto entries=api->browse({BrowseKind::playlistTracks,destination,{}},{},0).tracks;
    require(entries.size()==3 && entries[0].id==first && entries[1].id==second && entries[2].id==first,
            "Append did not preserve duplicates and track order");
    require(api->appendPlaylistTracks(destination,{"no-longer-accessible",second})==1,"Partial append count was lost");
    std::cout<<"PASS editable server playlist choices, ordered append, partial counts, and song membership"<<std::endl;
    const auto created=api->editOrdinaryPlaylist({PlaylistEdit::create,{},{},"Order test"});
    auto state=api->ordinaryPlaylist(created);
    require(state.name=="Order test" && state.entries.empty(),"Ordinary playlist creation lost its name or returned tracks");
    api->editOrdinaryPlaylist({PlaylistEdit::rename,created,state.revision,"Order & repeats"});
    api->appendPlaylistTracks(created,{first,second,first});
    state=api->ordinaryPlaylist(created);
    require(state.entries.size()==3 && state.name=="Order & repeats" && state.entries[2].position==3 &&
            state.entries[2].song==first,"Playlist editor did not preserve repeated tracks");
    PlaylistChange move{PlaylistEdit::move,created,state.revision,{},3,2,first,second};
    api->editOrdinaryPlaylist(move);
    bool stale=false;
    try {api->editOrdinaryPlaylist(move);} catch (const Error&) {stale=true;}
    require(stale,"A stale edit changed another track");
    state=api->ordinaryPlaylist(created);
    require(state.entries[0].song==first && state.entries[1].song==first && state.entries[2].song==second,
            "Moving a repeated track changed the wrong position");
    api->editOrdinaryPlaylist({PlaylistEdit::remove,created,state.revision,{},2,0,first});
    state=api->ordinaryPlaylist(created);
    require(state.entries.size()==2 && state.entries[0].song==first && state.entries[1].song==second,
            "Removing a duplicate removed the wrong entry");
    api->editOrdinaryPlaylist({PlaylistEdit::erase,created,state.revision,{}});
    auto remaining=api->editablePlaylists();
    require(std::none_of(remaining.begin(),remaining.end(),[&](const auto& list){return list.id==created;}),
            "A deleted playlist remained in the chooser");
    std::cout<<"PASS ordinary playlist creation, rename, positional move and removal, stale edit refusal, and deletion"<<std::endl;
    const std::string m3u="\xef\xbb\xbf#EXTM3U\r\n#PLAYLIST:Imported mix\r\n/music/"+second+
        ".flac\r\n/music/missing.flac\r\n/music/"+first+".flac\r\n/music/"+second+".flac\r\n";
    require(api->importPlaylist(m3u,"Filename fallback").starts_with("Imported 3 of 4 tracks"),
            "Import did not report the server's matched track count");
    auto imported=api->browse({BrowseKind::playlists,{},{}}, "Imported mix",0);
    require(imported.items.size()==1,"The imported M3U title was lost");
    const auto importedId=imported.items.front().target.id;
    state=api->ordinaryPlaylist(importedId);
    require(state.entries.size()==3 && state.entries[0].song==second && state.entries[1].song==first &&
            state.entries[2].song==second, "M3U import changed order or lost a duplicate");
    bool invalidImage=false;
    try {api->setPlaylistImage(importedId,{},std::string("not an image"));} catch (const Error&) {invalidImage=true;}
    require(invalidImage && api->ordinaryPlaylist(importedId).uploadedImage.empty(),"Invalid artwork was accepted");
    constexpr char pixel[]="GIF89a\x01\0\x01\0\x80\0\0\0\0\0\xff\xff\xff"
                           ",\0\0\0\0\x01\0\x01\0\0\x02\x02\x44\x01\0;";
    api->setPlaylistImage(importedId,{},std::string(pixel,sizeof(pixel)-1));
    state=api->ordinaryPlaylist(importedId);
    require(!state.uploadedImage.empty(),"Server did not retain uploaded artwork");
    bool changedImage=false;
    try {api->setPlaylistImage(importedId,{},std::nullopt);} catch (const Error&) {changedImage=true;}
    require(changedImage,"Stale image removal was accepted");
    api->setPlaylistImage(importedId,state.uploadedImage,std::nullopt);
    require(api->ordinaryPlaylist(importedId).uploadedImage.empty(),"Server retained removed artwork");
    std::cout<<"PASS M3U import, unresolved paths, preserved repeats, binary artwork upload and removal"<<std::endl;
}

void checkSavedQueues(HttpClient& http,const Server& account,EventsFixture& fixture,const std::vector<std::string>& songs) {
    auto queues=http.connect(account);
    require(queues->savedQueue().tracks.empty(),"New account unexpectedly had a saved queue");
    const std::vector<std::string> order{songs.at(1),songs.at(0),songs.at(1)};
    queues->saveQueue(order,2,11223);
    const auto saved=http.connect(account)->savedQueue();
    require(saved.currentIndex==2 && saved.positionMs==11223 && saved.tracks.size()==order.size() &&
            std::equal(order.begin(),order.end(),saved.tracks.begin(),[](const std::string& id,const Track& track){return id==track.id;}),
            "Saved queue lost order, repeated-song index, or millisecond position");
    queues->saveQueue({},-1,0);
    require(queues->savedQueue().tracks.empty(),"Saving an empty player queue did not clear the server copy");
    {std::lock_guard lock(fixture.mutex);fixture.legacyQueue=true;}
    auto legacyAccount=account;
    legacyAccount.softwareType="subsonic";
    auto legacy=http.connect(legacyAccount);
    legacy->saveQueue(order,1,1721);
    auto original=legacy->savedQueue();
    require(original.tracks.size()==3 && original.currentIndex==1 && original.positionMs==1721,
            "The original Subsonic queue endpoints lost the selected song or time");
    bool ambiguous=false;
    try {legacy->saveQueue(order,2,4444);} catch (const Error&) {ambiguous=true;}
    require(ambiguous && legacy->savedQueue().positionMs==1721,"An ambiguous song ID overwrote a saved queue");
    {std::lock_guard lock(fixture.mutex);fixture.legacyQueue=false;}
    std::cout<<"PASS saved queue round trip with repeated tracks, resume position, and empty queue"<<std::endl;
}
}

void checkNavidrome(httplib::Server& server,Loopback loopback,const std::string& user,const std::string& password,
                    const std::string& token,std::atomic_bool& jukeboxAllowed,std::atomic_bool& sharingEnabled,
                    std::atomic_bool& accountIsAdmin,const std::vector<std::string>& songs,std::atomic_bool& transcodingConfigured) {
    EventsFixture fixture;
    server.set_pre_routing_handler([&](const auto& req,auto& res) {return fixture.handle(req,res,token,user,password);});
    const int port=server.bind_to_any_port(loopback.address());
    require(port>0,"Cannot bind the Navidrome test listener");
    std::thread listener([&] {server.listen_after_bind();});
    auto shutdown=[&] {
        {std::lock_guard lock(fixture.mutex);fixture.stopping=true;}
        fixture.wake.notify_all();
        server.stop();
        listener.join();
    };
    try {
        server.wait_until_ready();
        Store store(std::filesystem::temp_directory_path()/("Navidrome-"+randomHex()));
        Server account;
        account.name="Event test";
        account.url=loopback.origin(port);
        account.user=user;
        account.password=password;
        HttpClient http;
        std::vector<Server> accounts{account};
        store.saveProfiles(accounts,128,false);
        account=store.server(accounts.front().id);
        store.rememberServerSoftware(account,http.connect(account)->querySoftwareType());
        account=store.server(account.id);
        require(account.isNavidrome(),"Imposter discovery did not enable the native API");
        const auto stations=http.connect(account)->radioStations();
        require(stations.size()==1 && stations.front().name=="Signal & Sound" &&
                stations.front().streamUrl==account.url+"/station.wav?channel=1&quality=full",
                "Internet Radio did not preserve the direct HTTP stream or excluded the wrong station");
        bool adminRequired=false;
        try { http.connect(account)->missingTracks(); } catch (const Error&) { adminRequired=true; }
        require(adminRequired,"An ordinary account could manage missing tracks");
        accountIsAdmin=true;
        auto missingApi=http.connect(account);
        auto missing=missingApi->missingTracks();
        require(missing.size()==3 && missing.front().title=="Encore" &&
                decodeMediaMetadata(encodeMediaMetadata(missing.front().metadata)).missing,
                "Missing track metadata did not survive the catalog round trip");
        bool emptyRejected=false;
        try {missingApi->clearMissingTracks({});} catch (const Error&) {emptyRejected=true;}
        require(emptyRejected,"An empty selection sent an unscoped purge");
        missingApi->clearMissingTracks({"lost & found","old mix"});
        auto remaining=missingApi->missingTracks();
        require(remaining.size()==1 && remaining.front().id=="control","Clear did not preserve the unselected missing track");
        accountIsAdmin=false;
        std::cout<<"PASS admin-only missing tracks, cached status, and scoped removal"<<std::endl;
        checkDiscOrder(http,account);
        checkMusicTags(http,account);
        checkCatalog(fixture,store,http,account.id,sharingEnabled);
        checkLibraries(fixture,http,account);
        checkFailures(fixture,store,http,account);
        {std::lock_guard lock(fixture.mutex);fixture.overlay=false;}
        checkPlaylistEditor(http,account,songs);
        checkSavedQueues(http,account,fixture,songs);
        checkJukebox(*http.connect(account),jukeboxAllowed,songs);
        auto api=http.connect(account);
        auto limited=api->scanProgress(ScanCommand::status);
        checkPlayerProfiles(*http.connect(account),false);
        require(!limited.canStart && !limited.running,"A listener was offered administrator scan controls");
        bool directoryDenied=false;
        try {http.connect(account)->userDirectory();} catch (const Error&) {directoryDenied=true;}
        require(directoryDenied,"An ordinary account could manage server users");
        bool scanDenied=false;
        try {api->scanProgress(ScanCommand::full);} catch (const Error&) {scanDenied=true;}
        require(scanDenied,"An ordinary listener could start a full scan");
        accountIsAdmin=true;
        auto idle=api->scanProgress(ScanCommand::status);
        checkPlayerProfiles(*http.connect(account),true);
        transcodingConfigured=false;
        auto locked=http.connect(account);
        auto lockedProfiles=locked->playerDirectory(PlayerAdminPage::profiles);
        require(!lockedProfiles.editProfiles && !lockedProfiles.profiles.empty(),"Disabled profile configuration hid the list or allowed writes");
        bool profileDenied=false;
        try {locked->removeTranscoding(lockedProfiles.profiles.front());} catch (const Error&) {profileDenied=true;}
        require(profileDenied,"Removed a profile with transcoding configuration disabled");
        transcodingConfigured=true;
        auto userAdminApi=http.connect(account);
        checkUserDirectory(*userAdminApi);
        require(!idle.running && idle.canStart,"The scan controls did not reflect administrator access");
        for (auto mode:{ScanCommand::quick,ScanCommand::full}) {
            auto starting=api->scanProgress(mode);
            require(starting.running && starting.scanType==(mode==ScanCommand::full ? "full" : "quick"),
                    "The server did not start the selected scan mode");
            auto running=api->scanProgress(ScanCommand::status);
            require(running.running && running.files==11 && running.folders==3 && !api->scanProgress(ScanCommand::status).running,
                    "Scan progress did not reflect completion");
        }
        std::cout<<"PASS quick and full server scans, progress, and completion"<<std::endl;
        accountIsAdmin=false;
        bool revokedDirectory=false;
        try {userAdminApi->userDirectory();} catch (const Error&) {revokedDirectory=true;}
        require(revokedDirectory,"A previously authenticated administrator retained user access after losing the role");
        const auto url=api->createSharingLink(songs.at(0));
        require(api->hasShareRole() && url.starts_with(account.url+"/share/"),
                "Expected a public sharing link from Navidrome");
        auto findShare=[&](const auto& records) {
            return std::find_if(records.begin(),records.end(),[&](const auto& row){return row.url==url;});
        };
        auto records=api->managedShares();
        auto found=findShare(records);
        require(found!=records.end() && found->owner==account.user && found->downloadsEnabled,
                "The new share was missing its public link, owner, or server download permission");
        auto saved=*found;
        saved.description="Room for A & B";
        saved.downloadable=true;
        saved.expiresAt="2031-11-11T23:37:00Z";
        api->saveShare(saved);
        bool stale=false;
        try {api->revokeShare(saved);} catch (const Error&) {stale=true;}
        require(stale,"Revoked a share changed by another client");
        records=api->managedShares();
        found=findShare(records);
        require(found!=records.end() && found->description==saved.description && found->downloadable &&
                found->expiresAt==saved.expiresAt,"The edited share lost its expiry, description, or download option");
        api->revokeShare(*found);
        records=api->managedShares();
        require(findShare(records)==records.end(),"Revoked share remained in the list");
        sharingEnabled=false;
        require(!api->hasShareRole(),"Disabled sharing still advertised permission");
        bool denied=false;
        try {api->createSharingLink(songs.at(0));} catch (const Error&) {denied=true;}
        require(denied,"Created a link after sharing was disabled");
        std::cout<<"PASS sharing link creation and revoked sharing permission"<<std::endl;
        checkRadioUI(account);
    } catch (...) {shutdown();throw;}
    shutdown();
}
}
