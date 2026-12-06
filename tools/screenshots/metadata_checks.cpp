#include "demo.hpp"
#include "catalog/year_tag.hpp"
#include "library/library_view.hpp"
#include "storage/store.hpp"

namespace demo {
using namespace tangerine;

const char metadataSongs[] = R"([
    {"albumId":"metadata","id":"early","year":"2000\\\\2000-05-09"},
    {"albumId":"metadata","id":"later","year":2000,"tags":{"year":["2000","2000-10-03"]}},
    {"albumId":"metadata","id":"reissue","year":"1998\\\\2021"},
    {"albumId":"metadata","id":"unknown","year":"spring"}
])";

namespace {
void require(bool ok, const char* message) {
    if (!ok) throw Error(message);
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
    const BrowseLocation album{BrowseKind::albumTracks,"metadata",{}};
    const auto directory=std::filesystem::temp_directory_path()/("MusicTags-"+randomHex());
    {
        Store cache(directory);
        account.id=0;
        std::vector<Server> accounts{account};
        cache.saveProfiles(accounts,128,false);
        account=accounts.front();
        auto page=http.connect(account)->albumSongs(album.id,0);
        require(page.tracks.size()==4 && browseField(page.tracks[0],"year")=="2000-05-09" &&
                page.tracks[1].year==2000 && browseField(page.tracks[1],"year")=="2000-10-03" &&
                browseField(page.tracks[2],"year")=="1998 / 2021","Server Year tags lost precision");
        cache.rememberPage(account.id,album,true,0,page);
    }
    Store cache(directory);
    checkYears(cache.browseList(account.id,album,{}));
    std::cout<<"PASS compound Year display, sorting, year filters, and decade presets after reopening the cache"<<std::endl;
}
}
