#include "demo.hpp"
#include "catalog/year_tag.hpp"
#include "library/library_view.hpp"
#include "storage/catalog_writer.hpp"
#include "storage/store.hpp"

namespace demo {
using namespace tangerine;

const char metadataSongs[] = R"json([
    {"albumId":"metadata","id":"early","year":"2000\\\\2000-05-09","title":"  ","path":"Music/CD2/07 - Blue Monday.flac","artist":"New Order","album":"Singles","tags":{"writer":["AC/DC","Second Writer"],"id":["Private ID"],"pressing":["Blue Vinyl"],"edition,%":["Original"]}},
    {"albumId":"metadata","album":"Singles","artists":[{"name":"AC/DC"}],"id":"later","year":2000,"tags":{"year":["2000","2000-10-03"],"writer":["Another Writer"]},"title":"Tagged title","path":"Music\\Disc 02\\Different name.flac","discNumber":"1/3"},
    {"albumId":"metadata","album":"Singles","id":"reissue","title":"Remix (feat. Guest Singer)","artist":"Earth, Wind & Fire","artists":[{"name":"Different spelling"}],"year":2021,"tags":{"year":["1998\\\\2021"]},"date":"2021-04-08","path":"Music\\disc 03\\Bizarre.Love.Triangle.flac","track":"2-6"},
    {"albumId":"metadata","album":"Singles","id":"unknown","displayArtist":"AC/DC feat. Guest Singer","artist":"AC/DC","artists":[{"name":"AC/DC"},{"name":"Guest Singer"}],"year":"spring","track":106,"path":"Music/CD2 Mix/106.flac"}
])json";

namespace {
void require(bool ok, const char* message) {
    if (!ok) throw Error(message);
}
void checkHundreds(HttpClient& http,Server account) {
    const auto directory=std::filesystem::temp_directory_path()/("NumberedAlbums-"+randomHex());
    const BrowseLocation album{BrowseKind::albumTracks,"hundreds","Numbered album"};
    const BrowseLocation playlist{BrowseKind::playlistTracks,"excerpt","Excerpt"};
    const BrowseLocation library{BrowseKind::tracks,{},{}};
    auto songs=http.connect(account)->albumSongs(album.id,0);
    require(songs.tracks.size()==5,"Missing server track numbers");
    {
        Store cache(directory);
        account.id=0;
        std::vector<Server> profiles{account};
        cache.saveProfiles(profiles,128,false);
        account=cache.server(profiles[0].id);
        for (auto& song : songs.tracks) song.server=account.id;
        BrowsePage excerpt;
        excerpt.tracks={songs.tracks[0],songs.tracks[3]};
        cache.rememberPage(account.id,playlist,true,0,excerpt);
        require(excerpt.tracks[1].playingTrack()==101,"A partial playlist established album numbering");
        cache.rememberPage(account.id,album,true,0,songs);
        require(songs.tracks[0].playingDisc()==2 && songs.tracks[0].playingTrack()==1,
                "The open album failed to recognize shuffled tracks starting at 101");
    }
    Store cache(directory);
    auto excerpt=cache.browseList(account.id,playlist,{});
    require(excerpt.tracks.size()==2 && excerpt.tracks[0].playingDisc()==2 && excerpt.tracks[1].playingDisc()==1,
            "Reopening a playlist lost its order or the album's disc numbers");
    bool discColumn=false;
    auto page=cache.browseList(account.id,album,{},&discColumn);
    require(discColumn && page.tracks.size()==5,"Inferred discs did not enable the Disc column");
    auto verify=[&](std::vector<std::pair<int,int>> expected) {
        std::vector<std::pair<int,int>> actual;
        for (const auto& t : page.tracks) actual.emplace_back(t.playingDisc(),t.playingTrack());
        require(actual==expected,"Hundreds numbering lost disc order or the track's tens digit");
    };
    verify({{1,1},{1,6},{1,10},{2,1},{2,10}});
    sortRows(page.tracks,defaultSort(BrowseKind::albumTracks),true);
    verify({{2,1},{2,10},{1,1},{1,6},{1,10}});
    require(browseField(cache.track(page.tracks[0].key),"track")=="1","Host metadata lost the resolved track number");

    CatalogWriter writer(cache.databasePath());
    auto publish=[&](const BrowsePage& entries,CatalogUpdate mode) {
        writer.begin();
        if (mode==CatalogUpdate::replaceObjects) writer.affected("ordinary");
        writer.append(library,entries);
        writer.publish(account,library,mode,{},nullptr);
    };
    publish(songs,CatalogUpdate::replaceList);
    Track ordinary=songs.tracks[0];
    ordinary.id="ordinary";
    ordinary.trackNumber=1;
    BrowsePage correction;
    correction.tracks.push_back(ordinary);
    publish(correction,CatalogUpdate::replaceObjects);
    require(cache.browseList(account.id,album,"106").tracks.at(0).playingTrack()==106,
            "An album that now starts at 1 kept the old numbering");
    publish({},CatalogUpdate::replaceObjects);
    require(cache.browseList(account.id,album,"106").tracks.at(0).playingTrack()==6,
            "A removed song still governed album numbering");
    std::cout<<"PASS album numbering from 101, two-digit positions, playlist excerpts, and catalog changes"<<std::endl;
}
void checkCompilations(Store& cache, Id server) {
    const BrowseLocation tracks{BrowseKind::tracks,{},{}};
    Track other;
    other.server=server;
    other.id="other-pressing-song";
    other.albumId="other-pressing";
    other.album="Singles";
    other.artist="Solo performer";
    other.albumArtist="Album credit";
    BrowsePage page;
    page.tracks.push_back(other);
    cache.rememberPage(server,tracks,true,0,page);
    const auto albums=cache.browseList(server,{BrowseKind::albums,{},{}},{});
    require(albums.items.size()==2,"Cached albums merged two releases with the same title");
    for (const auto& item : albums.items)
        require(item.subtitle==(item.target.id=="metadata" ? "Various Artists" : "Album credit"),
                "Cached compilations attributed the album to one song's performer");
    page=cache.browseList(server,tracks,{});
    auto remote=other;
    ++remote.server;
    remote.albumId="metadata";
    page.tracks.push_back(remote);
    ViewOptions options;
    options.mode=ViewMode::covers;
    const auto covers=projectRows(page,true,options,{},defaultSort(BrowseKind::tracks),false,{},{},[]{return false;});
    require(covers.albums.size()==3,"Cover view merged same-titled releases or mixed servers");
    for (const auto& group : covers.albums) {
        if (group.item.target.server!=server || group.item.target.id!="metadata") continue;
        require(group.rows.size()==4 && browseField(group.item,"albumArtist")=="Various Artists",
                "Compilation cover lost tracks or used the first track's credit");
        std::set<std::string> artists;
        for (const int row : group.rows) artists.insert(browseField(page.tracks[row],"artist"));
        require(artists.count("New Order") && artists.count("AC/DC"),"Compilation lost per-track performers");
    }
}
void checkCustomTags(Store& cache, Id server, const BrowsePage& page) {
    CustomTagFields tags;
    cache.browseList(server, {BrowseKind::tracks,{},{}}, {}, nullptr, &tags);
    CustomTagFields elsewhere;
    cache.browseList(server+1, {BrowseKind::tracks,{},{}}, {}, nullptr, &elsewhere);
    require(elsewhere.tracks.empty() && elsewhere.albums.empty(), "Server scopes shared tag definitions");
    const auto albumFields = viewFields(BrowseKind::albums, tags);
    require(findColumn(albumFields, "tag:pressing") && !findColumn(albumFields, "tag:writer"),
            "Album picker lost an album tag or acquired a track-only tag");
    const auto fields = viewFields(BrowseKind::tracks, tags);
    require(findColumn(fields, "tag:writer") && findColumn(fields, "tag:edition,%") &&
            findColumn(fields, "tag:id") && findColumn(fields, "id"), "Custom or built-in column missing");
    const auto order = savedSort(BrowseKind::tracks, "+tag:writer", defaultSort(BrowseKind::tracks));
    const auto sorted = sortIndices(page.tracks, order, false);
    require(page.tracks.at(sorted.at(0)).id == "early" && page.tracks.at(sorted.at(1)).id == "later",
            "Custom tag sort lost missing-value order");
    const auto& first = page.tracks.at(sorted.front());
    require(browseField(first, "tag:writer") == "AC/DC / Second Writer" &&
            browseField(first, "tag:id") == "Private ID" && browseField(first, "id") == "early",
            "Cached custom values lost punctuation, order, or their field identity");

    ViewOptions options;
    options.mode = ViewMode::filtered;
    options.filters = {"tag:writer"};
    options.trackColumns = {"name", "tag:edition,%"};
    options.columnPolicies["tracks"].pinned = {"tag:edition,%"};
    const auto stored = writeViewOptions(BrowseKind::tracks, options);
    const auto restored = readViewOptions(BrowseKind::tracks, stored, false);
    require(restored.filters == options.filters && restored.trackColumns == options.trackColumns &&
            restored.columnPolicies.at("tracks").pinned == options.columnPolicies.at("tracks").pinned,
            "Reopening a view lost a saved custom column or filter");
    FilterSelection selection;
    selection[0].insert(L"Second Writer");
    const auto filtered = projectRows(page, true, restored, selection, order, false, {}, {}, [] { return false; });
    require(filtered.matches.size() == 1 && page.tracks[filtered.matches[0]].id == "early" &&
            filtered.groups[0].front().songs == 4, "Custom filter lost a value or counted one song twice");
    std::cout << "PASS custom tag columns, independent values, sorting, and saved view settings" << std::endl;
}

void checkYears(BrowsePage page) {
    for (const auto& [text, expected] : std::vector<std::pair<std::string,std::string>>{
            {"2000/2000","2000"}, {"2000-05; 2000-05-09","2000-05-09"},
            {"2000 | 2000-2-29","2000-02-29"}, {"1999, 2001","1999 / 2001"},
            {"2000\\2000-05-09","2000-05-09"}, {"2000-01-01;2000-02-01","2000-01-01 / 2000-02-01"},
            {"1999;2001-02-29","1999;2001-02-29"}, {"3/4/05","3/4/05"}})
        require(displayYearTag(text)==expected,"Incorrect compound Year display");
    const auto choice=savedSort(BrowseKind::tracks,"+year",defaultSort(BrowseKind::tracks));
    for (const bool reverse : {false,true}) {
        sortRows(page.tracks,choice,reverse);
        std::vector<std::string> ids;
        for (const auto& t : page.tracks) ids.push_back(t.id);
        require(ids==(reverse ? std::vector<std::string>{"later","early","reissue","unknown"} :
                                std::vector<std::string>{"reissue","early","later","unknown"}),
                "Year order lost the month, day, or missing-value placement");
    }
    ViewOptions options;
    options.mode=ViewMode::filtered;
    options.filters={"year"};
    const auto project=[&](const FilterSelection& selection) {
        return projectRows(page,true,options,selection,choice,false,{},{},[]{ return false; });
    };
    const auto all=project({});
    require(all.groups[0].front().songs==4,"A multi-year track counted twice in All");
    for (const auto year : {L"1998",L"2021"}) {
        FilterSelection selection;
        selection[0].insert(year);
        auto filtered=project(selection);
        require(filtered.matches.size()==1 && page.tracks[filtered.matches[0]].id=="reissue",
                "A year filter lost the reissue");
    }
    options.musicPreset="2020";
    const auto decade=project({});
    require(decade.matches.size()==1 && page.tracks[decade.matches[0]].id=="reissue",
            "A decade preset missed the second tagged year");
}
}

void checkMusicTags(HttpClient& http, Server account) {
    checkHundreds(http,account);
    const BrowseLocation album{BrowseKind::albumTracks,"metadata",{}};
    auto subsonic=account;
    subsonic.softwareType.clear();
    auto api=http.connect(subsonic);
    checkYears(api->albumSongs(album.id,0));
    auto folder=api->browse({BrowseKind::directory,album.id,{}},"Blue Monday",0);
    require(folder.items.size()==1 && folder.items[0].target.title=="07 - Blue Monday",
            "OpenSubsonic folder search missed a filename-only song");
    folder=api->browse({BrowseKind::directory,album.id,{}},"Guest Singer",0);
    require(folder.items.size()==2,"OpenSubsonic folder search missed a guest artist");
    const auto directory=std::filesystem::temp_directory_path()/("MusicTags-"+randomHex());
    {
        Store cache(directory);
        account.id=0;
        std::vector<Server> accounts{account};
        cache.saveProfiles(accounts,128,false);
        account=accounts.front();
        auto page=http.connect(account)->albumSongs(album.id,0);
        require(page.tracks.size()==4 && page.tracks[0].title=="07 - Blue Monday" && page.tracks[0].discNumber==2 &&
                page.tracks[1].title=="Tagged title" && page.tracks[1].discNumber==1 &&
                page.tracks[2].title=="Remix (feat. Guest Singer)" && page.tracks[2].discNumber==2 &&
                page.tracks[3].trackNumber==106 && page.tracks[3].discNumber==0,
                "Title or disc fallback overwrote a tag or misread a path");
        require(page.tracks.size()==4 && browseField(page.tracks[0],"year")=="2000-05-09" &&
                page.tracks[1].year==2000 && browseField(page.tracks[1],"year")=="2000-10-03" &&
                browseField(page.tracks[2],"year")=="1998 / 2021-04-08" && browseField(page.tracks[3],"year")=="spring",
                "Server Year tags lost precision");
        cache.rememberPage(account.id,album,true,0,page);
        auto headers=http.connect(account)->changedObject(BrowseKind::albums,album.id);
        require(headers.items.size()==1 && browseField(headers.items.front(),"tag:pressing")=="Blue Vinyl",
                "The native album response lost its custom tag");
        cache.rememberPage(account.id,{BrowseKind::albums,{},{}},true,0,headers);
    }
    Store cache(directory);
    const auto byFilename=cache.browseList(account.id,album,"Blue Monday");
    require(byFilename.tracks.size()==1 && byFilename.tracks.front().title=="07 - Blue Monday" &&
            byFilename.tracks.front().discNumber==2 && byFilename.tracks.front().metadata.tags.count("filenameTitle"),
            "Filename search or disc inference failed after reopening the cache");
    ViewOptions options;
    options.musicPreset="missing";
    options.mode=ViewMode::list;
    require(projectRows(byFilename,true,options,{},defaultSort(BrowseKind::tracks),false,{},{},[]{return false;}).matches.size()==1,
            "A filename hid a missing Title tag from the music preset");
    const auto reopened = cache.browseList(account.id,album,{});
    checkCustomTags(cache, account.id, reopened);
    checkYears(reopened);
    const auto guest=cache.browseList(account.id,album,"Guest Singer");
    require(guest.tracks.size()==2,"Search missed a guest credited in the Title or Artist tag");
    for (const auto& song : guest.tracks)
        require(browseField(song,"artist")==(song.id=="reissue" ? "Earth, Wind & Fire" : "AC/DC feat. Guest Singer"),
                "The Artist column rewrote a formatted credit");
    std::cout<<"PASS search by guest in Title or Artist, preserving artist punctuation and join phrases"<<std::endl;
    checkCompilations(cache,account.id);
    std::cout<<"PASS compilation credits, per-track performers, and same-titled releases on multiple servers"<<std::endl;
    std::cout<<"PASS filename titles, offline search, disc folders, and explicit tag precedence"<<std::endl;
    std::cout<<"PASS compound Year display, sorting, year filters, and decade presets after reopening the cache"<<std::endl;
}
}
