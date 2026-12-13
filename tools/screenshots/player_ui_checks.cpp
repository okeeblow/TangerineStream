#include "demo.hpp"
#include "host/ml_sdk.hpp"
#include "resources/resources.h"
#include "storage/store.hpp"
#include "ui/dpi.hpp"
#include "playback/input_bridge.hpp"
#include "tangerine_product.h"
#include <fstream>
#include <sstream>
#include <thread>

namespace demo {
namespace {
namespace fs=std::filesystem;
using namespace tangerine;
constexpr int queryId=1206, playlistId=1122, jumpId=4918, modeId=4933, resultsId=0x7155;
std::wstring profile, desktopName, menuChoice;
std::map<std::wstring, bool> mutedChecks;
bool editorChecksMatched = false;
UINT_PTR nextNavigationId=40, albumsNavigationId=0, tracksNavigationId=0;
std::vector<UINT_PTR> radioNavigationIds;
std::vector<std::wstring> queuedFiles, queuedTitles;
int starts=0;
int nativeQueries=0;
bool jumpRequested=false;
HWND toolFrame=nullptr;
int playerState=0, analyzerRequests=0, analyzerReads=0;
void __cdecl requestAnalyzer(int want) { analyzerRequests+=want ? 1 : -1; }
char* __cdecl readAnalyzer(char* bins) {
    ++analyzerReads;
    std::fill_n(bins,75,6);
    return bins;
}
int __cdecl readMeter(int channel) { return channel ? 0 : 255; }
std::vector<std::wstring> droppedTitles;

void require(bool ok,const char* why) {if (!ok) throw Error(why);}
std::wstring caption(HWND window) {
    std::wstring text(GetWindowTextLengthW(window)+1,L'\0');
    text.resize(GetWindowTextW(window,text.data(),static_cast<int>(text.size())));
    return text;
}
void verifyDesktop(DWORD thread) {
    wchar_t name[128]{};
    DWORD bytes=0;
    require(thread && GetUserObjectInformationW(GetThreadDesktop(thread),UOI_NAME,name,sizeof(name),&bytes) &&
            desktopName==name,"The test window is outside its private desktop");
}

UINT selectedMenuCommand(HMENU menu) {
    wchar_t text[128]{};
    for (int i=0;i<GetMenuItemCount(menu);++i) {
        if (GetMenuStringW(menu,i,text,128,MF_BYPOSITION) && menuChoice==text) return GetMenuItemID(menu,i);
        if (HMENU child=GetSubMenu(menu,i))
            if (auto command=selectedMenuCommand(child)) return command;
    }
    return 0;
}

bool menuCheckIsMuted(const MLSKINNEDPOPUP& popup, UINT id) {
    const auto screen=GetDC(popup.hwnd);
    const auto dc=CreateCompatibleDC(screen);
    const auto bitmap=CreateCompatibleBitmap(screen,48,24);
    const auto previous=SelectObject(dc,bitmap);
    DRAWITEMSTRUCT item{};
    item.CtlType=ODT_MENU; item.itemID=id; item.hwndItem=reinterpret_cast<HWND>(popup.hmenu);
    item.hDC=dc; item.rcItem={0,0,48,24}; item.itemState=ODS_CHECKED;
    FillRect(dc,&item.rcItem,GetSysColorBrush(COLOR_WINDOW));
    const auto ink=GetSysColor(COLOR_WINDOWTEXT);
    SetPixelV(dc,16,12,ink);
    SendMessageW(popup.hwnd,WM_DRAWITEM,0,reinterpret_cast<LPARAM>(&item));
    const bool muted=GetPixel(dc,16,12)!=ink;
    SelectObject(dc,previous); DeleteObject(bitmap); DeleteDC(dc); ReleaseDC(popup.hwnd,screen);
    return muted;
}

LRESULT CALLBACK hostProc(HWND window,UINT msg,WPARAM w,LPARAM l) {
    if (msg==WM_COMMAND && LOWORD(w)==40194) {
        jumpRequested=true;
        return 0;
    }
    if (msg==WM_WA_IPC) {
        if (l==IPC_GET_EMBEDIF && w) {
            auto& bounds=reinterpret_cast<embedWindowState*>(w)->r;
            toolFrame=CreateWindowExW(0,L"Static",L"",WS_POPUP,0,0,bounds.right-bounds.left,
                                      bounds.bottom-bounds.top,window,nullptr,GetModuleHandleW(nullptr),nullptr);
            return reinterpret_cast<LRESULT>(toolFrame);
        }
        if (l==1335) return reinterpret_cast<LRESULT>(profile.c_str());
        if (l==IPC_GETVERSION) return 0x5666;
        if (l==IPC_ISPLAYING) return playerState;
        if (l==IPC_DELETE) { queuedFiles.clear(); queuedTitles.clear(); }
        if (l==IPC_STARTPLAY) ++starts;
        if (l==IPC_ENQUEUEFILEW && w) {
            auto& item=*reinterpret_cast<enqueueFileWithMetaStructW*>(w);
            queuedFiles.emplace_back(item.filename);
            queuedTitles.emplace_back(item.title ? item.title : L"");
        }
        if (l==IPC_GETSADATAFUNC && w==1) return reinterpret_cast<LRESULT>(requestAnalyzer);
        if (l==IPC_GETSADATAFUNC && w==2) return reinterpret_cast<LRESULT>(readAnalyzer);
        if (l==IPC_GETVUDATAFUNC) return reinterpret_cast<LRESULT>(readMeter);
        return 0;
    }
    if (msg==WM_ML_IPC) {
        if (l==ML_IPC_HANDLEDRAG) {
            reinterpret_cast<mlDropItemStruct*>(w)->result=1;
            return 0;
        }
        if (l==ML_IPC_HANDLEDROP) {
            const auto& drop=*reinterpret_cast<mlDropItemStruct*>(w);
            if (drop.type==ML_TYPE_ITEMRECORDLISTW) {
                const auto& tracks=*static_cast<itemRecordListW*>(drop.data);
                for (int i=0;i<tracks.Size;++i) droppedTitles.emplace_back(tracks.Items[i].title);
            }
            return 0;
        }
        if (l==ML_IPC_NAVCTRL_INSERTITEM) {
            const auto& item=reinterpret_cast<NAVINSERTSTRUCT*>(w)->item;
            ++nextNavigationId;
            if (item.pszText && std::wstring_view(item.pszText)==L"Albums") albumsNavigationId=nextNavigationId;
            if (item.pszText && std::wstring_view(item.pszText)==L"Tracks") tracksNavigationId=nextNavigationId;
            if (item.pszText && std::wstring_view(item.pszText)==L"Internet Radio") radioNavigationIds.push_back(nextNavigationId);
            return nextNavigationId;
        }
        if (l==ML_IPC_NAVITEM_GETINFO) {
            auto& item=*reinterpret_cast<NAVITEM*>(w);
            item.id=reinterpret_cast<UINT_PTR>(item.hItem);
            return TRUE;
        }
        if (l==ML_IPC_TRACKSKINNEDPOPUPEX) {
            const auto& popup=*reinterpret_cast<MLSKINNEDPOPUP*>(w);
            auto menu=popup.hmenu;
            mutedChecks.clear();
            for (int i=0;i<GetMenuItemCount(menu);++i) {
                wchar_t text[128]{};
                MENUITEMINFOW item{};
                item.cbSize=sizeof(item);
                item.fMask=MIIM_STATE|MIIM_CHECKMARKS;
                if (GetMenuItemInfoW(menu,i,TRUE,&item) && (item.fState&MFS_CHECKED) &&
                    GetMenuStringW(menu,i,text,128,MF_BYPOSITION))
                    mutedChecks[text]=item.hbmpChecked && menuCheckIsMuted(popup,GetMenuItemID(menu,i));
            }
            return selectedMenuCommand(menu);
        }
        return 0;
    }
    return DefWindowProcW(window,msg,w,l);
}

INT_PTR CALLBACK playlistDialog(HWND window,UINT msg,WPARAM w,LPARAM) {
    if (msg==WM_COMMAND && LOWORD(w)==queryId && HIWORD(w)==EN_CHANGE) {
        ++nativeQueries;
        SendDlgItemMessageW(window,playlistId,LB_RESETCONTENT,0,0);
        if (caption(GetDlgItem(window,queryId))==L"Test song")
            SendDlgItemMessageW(window,playlistId,LB_ADDSTRING,0,reinterpret_cast<LPARAM>(L"Test song on playlist"));
        return TRUE;
    }
    return FALSE;
}

HWND makeJumpWindow(HINSTANCE module) {
    struct {DLGTEMPLATE dialog; WORD menu,windowClass,title;} description{};
    description.dialog.style=WS_OVERLAPPEDWINDOW;
    description.dialog.cx=320; description.dialog.cy=200;
    HWND window=CreateDialogIndirectParamW(module,&description.dialog,nullptr,playlistDialog,0);
    require(window!=nullptr,"Could not create the host jump dialog");
    SetWindowTextW(window,L"Jump To File");
    auto control=[&](const wchar_t* type,const wchar_t* text,int id,int y,int height) {
        require(CreateWindowExW(0,type,text,WS_CHILD|WS_VISIBLE,8,y,400,height,window,
                reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),module,nullptr)!=nullptr,"Could not create jump control");
    };
    control(L"Static",L"Search playlist",-1,5,18);
    control(L"Edit",L"",queryId,24,24);
    control(L"ListBox",L"",playlistId,54,150);
    control(L"Button",L"&Jump to file",jumpId,210,24);
    control(L"Button",L"Playlist mode",modeId,240,24);
    ShowWindow(window,SW_SHOWNOACTIVATE);
    return window;
}
template<class Predicate>
void pumpUntil(const char* message,Predicate ready) {
    const auto end=GetTickCount64()+5000;
    for (;;) {
        MSG msg{};
        while (PeekMessageW(&msg,nullptr,0,0,PM_REMOVE)) {
            TranslateMessage(&msg); DispatchMessageW(&msg);
        }
        if (ready()) return;
        require(GetTickCount64()<end,message);
        MsgWaitForMultipleObjects(0,nullptr,FALSE,30,QS_ALLINPUT);
    }
}
void pressJ(HWND target) {
    verifyDesktop(GetWindowThreadProcessId(target,nullptr));
    require(PostMessageW(target,WM_KEYDOWN,'J',1)!=FALSE,"Could not post J to the private test window");
}
void seedJump(const fs::path& directory) {
    Store store(directory);
    std::vector<Server> accounts(2);
    for (int i=0;i<2;++i) {
        accounts[i].name=i?"Second server":"First server";
        accounts[i].url=Loopback{i==1}.origin(1);
        accounts[i].user=std::to_string(i);
        accounts[i].password="fixture";
    }
    store.saveProfiles(accounts,128,false);
    store.setOfflineMode(true);
    for (const auto& account:accounts) {
        Track song;
        song.server=account.id;
        song.id="song-"+account.user;
        song.title="Test song "+account.user;
        song.albumId="main";
        BrowsePage page;
        page.tracks.push_back(song);
        song.id="guest-"+account.user;
        song.albumId="live";
        song.title=account.user=="0" ? "Night (feat. Guest Singer)" : "Live set";
        song.artist=account.user=="0" ? "Earth, Wind & Fire" : "AC/DC feat. Guest Singer";
        page.tracks.push_back(song);
        store.rememberPage(song.server,{BrowseKind::tracks,{},{}},true,0,page);
        if (account.user=="0") {
            store.rememberServerSoftware(store.server(account.id),"navidrome");
            const auto profile=store.server(account.id);
            store.updateLibraries(profile,{{"1","Studio"},{"2","Live & rare"}});
            store.indexLibrary(profile,"1",{"main"});
            store.indexLibrary(profile,"2",{"live"});
        }
    }
}
void checkJump(HWND player,HWND library,HINSTANCE module) {
    require(radioNavigationIds.size()==2,"Internet Radio should appear once per server, not once per library");
    pressJ(library);
    pumpUntil("Library J did not ask the host to open Jump To File",[] {return jumpRequested;});
    auto dialog=makeJumpWindow(module);
    verifyDesktop(GetWindowThreadProcessId(dialog,nullptr));
    auto edit=GetDlgItem(dialog,queryId), list=GetDlgItem(dialog,playlistId);
    RECT original{};GetWindowRect(edit,&original);
    auto results=[&] {return GetDlgItem(dialog,resultsId);};
    auto matches=[&](int count) {return results() && ListView_GetItemCount(results())==count;};
    auto resultTitle=[&](int row) {
        // Owner-data list views ask the parent for the text of each visible row.
        wchar_t text[128]{};
        NMLVDISPINFOW display{};
        display.hdr={results(),resultsId,LVN_GETDISPINFOW};
        display.item.mask=LVIF_TEXT;
        display.item.iItem=row;
        display.item.pszText=text;
        display.item.cchTextMax=128;
        SendMessageW(dialog,WM_NOTIFY,resultsId,reinterpret_cast<LPARAM>(&display));
        return std::wstring(text);
    };
    auto serverMode=[&] {
        pumpUntil("Library J did not select Jump To Song",[&] {return caption(dialog)==L"Jump To Song";});
        require(matches(0) && !IsWindowVisible(list) && IsWindowVisible(results()) && GetFocus()==edit &&
                !IsWindowEnabled(GetDlgItem(dialog,jumpId)) &&
                caption(GetDlgItem(dialog,jumpId))==L"&Jump To Song","Incorrect initial server search");
        RECT current{};GetWindowRect(edit,&current);
        require(current.right-current.left==original.right-original.left,"Jump To Song narrowed the native query control");
    };
    auto choose=[&](const wchar_t* name) {
        menuChoice=name;
        SendDlgItemMessageW(dialog,modeId,BM_CLICK,0,0);
    };
    auto restored=[&] {
        return caption(dialog)==L"Jump To File" && !results() && IsWindowVisible(list) &&
            caption(GetDlgItem(dialog,jumpId))==L"&Jump to file" && caption(GetDlgItem(dialog,modeId))==L"Playlist mode" &&
            caption(GetDlgItem(dialog,-1))==L"Search playlist" && SendMessageW(list,LB_GETCOUNT,0,0)==1;
    };
    serverMode();
    int before=nativeQueries;
    SetWindowTextW(edit,L"Guest Singer");
    pumpUntil("Jump To Song missed a guest credit",[&] {return matches(2);});
    require(resultTitle(0)==L"Earth, Wind & Fire - Night (feat. Guest Singer)" &&
            resultTitle(1)==L"AC/DC feat. Guest Singer - Live set","Jump To Song changed a guest credit");
    SetWindowTextW(edit,L"Test song");
    pumpUntil("Missing matches across the two servers",[&] {return matches(2) && resultTitle(0)==L"Test song 0";});
    wchar_t heading[128]{};
    LVCOLUMNW column{};column.mask=LVCF_TEXT;column.pszText=heading;column.cchTextMax=128;
    require(ListView_GetColumn(results(),0,&column) && std::wstring(heading)==L"2 matching tracks" &&
            resultTitle(0)==L"Test song 0" && resultTitle(1)==L"Test song 1" && nativeQueries==before,
            "The server query reached the playlist or returned incorrect tracks");
    choose(L"First server");
    pumpUntil("Server scope did not narrow results",[&] {return matches(1);});
    require(resultTitle(0)==L"Test song 0","Search returned a track from the other server");
    choose(L"    \u2022  Live && rare");
    SetWindowTextW(edit,L"Guest Singer");
    pumpUntil("Library scope did not select its recording",[&] {
        return matches(1) && resultTitle(0)==L"Earth, Wind & Fire - Night (feat. Guest Singer)";
    });
    SetWindowTextW(edit,L"Test song");
    pumpUntil("Jump to Song included a track outside the library",[&] {
        return matches(0) && ListView_GetColumn(results(),0,&column) && std::wstring(heading)==L"0 matching tracks";
    });
    pressJ(library);
    pumpUntil("Library J did not restore all servers",[&] {return matches(2);});
    choose(L"Current playlist");
    require(restored() && nativeQueries>before,"Current playlist did not restore the native controls and query");
    pressJ(library);
    serverMode();
    SetWindowTextW(edit,L"Test song");
    pumpUntil("Switching back did not search both servers",[&] {return matches(2);});
    pressJ(player);
    pumpUntil("Player J did not restore Jump To File",restored);
    pressJ(library);
    serverMode();
    SetWindowTextW(edit,L"Test song");
    choose(L"Current playlist");
    require(restored(),"Switching during a server query lost playlist mode");
    DestroyWindow(dialog);
    std::cout<<"PASS Jump To Song / Jump To File: library J, two-server and one-server results, playlist menu, player J, native captions and query width"<<std::endl;
}

void seedAlbums(const fs::path& directory) {
    Store store(directory);
    std::vector<Server> accounts(1);
    accounts[0].name="Album fixture";
    accounts[0].url=Loopback{false}.origin(1);
    accounts[0].user="fixture";
    accounts[0].password="fixture";
    store.saveProfiles(accounts,128,false);
    store.setOfflineMode(true);
    const Id server=accounts[0].id;
    BrowsePage albums, allTracks;
    for (const auto number : {1,2}) {
        const auto id=std::to_string(number);
        LibraryItem album{{BrowseKind::albumTracks,id,number==1 ? "&TWICE" :
            "Work It Out from Sonic R (Original Soundtrack, Remixes, and Instrumental Versions)",server},"Artist",{},number};
        albums.items.push_back(album);
        BrowsePage songs;
        for (int track=1; track<=number; ++track) {
            Track song;
            song.server=server;
            song.id=id+"-"+std::to_string(track);
            song.title=number==1 ? "Short title" : track==1 ? "Work It Out" : "Work It Out (Extended Instrumental Mix)";
            song.album=album.target.title;
            song.albumId=id;
            song.duration=210;
            song.trackNumber=number==1 ? track : (track==1 ? 101 : 110);
            song.artist=number==1 ? "The Orchestra and Chorus" : "Richard Jacques featuring TJ Davis and the Orchestra";
            song.genre="Pop";
            // Only the other album tags disc 1. The open album has no disc tags.
            song.discNumber=number==2 ? 1 : 0;
            song.suffix="flac";
            song.year=2026;
            song.metadata.tags["year"]=number==1 ? R"(2026\\2026-12-01\\2031)" : R"(2026\\2026)";
            if (number==1) song.metadata.tags["created"]="2026-12-05T00:30:00Z";
            song.metadata.tags["bpm"]="0";
            song.metadata.missing=number==1 && track==1;
            if (number==2) song.metadata.tags["bpm"]=track==1 ? "120.25" : "120.5";
            songs.tracks.push_back(song);
            allTracks.tracks.push_back(song);
        }
        store.rememberPage(server,album.target,true,0,songs);
    }
    LibraryItem radioIntros{{BrowseKind::albumTracks,"intros","Z radio introductions",server},{},{},150};
    albums.items.push_back(radioIntros);
    store.rememberPage(server,{BrowseKind::albums,{},{}},true,0,albums);
    // A first screen without artist tags must not hide credits elsewhere in the loaded list.
    for (int i=1;i<=150;++i) {
        Track intro;
        intro.server=server;
        intro.id="intro-"+std::to_string(i);
        intro.title="! Intro "+std::to_string(i);
        intro.album=radioIntros.target.title;
        intro.albumId=radioIntros.target.id;
        if (i<=4) {
            intro.discNumber=(i%2) ? 2 : 1;
            intro.trackNumber=i>2 ? 1 : 2;
        }
        if (i==150) intro.metadata.customTags["session writer"]={"AC/DC","Second Writer"};
        intro.suffix="flac";
        allTracks.tracks.push_back(std::move(intro));
    }
    store.rememberPage(server,{BrowseKind::tracks,{},{}},true,0,allTracks);
    for (const auto& song : allTracks.tracks) {
        if (!song.discNumber) continue;
        auto file=store.partialPath(song.key);
        require(store.reserve(song.key,1,false),"Could not reserve offline album fixture");
        std::ofstream(file,std::ios::binary).put('x');
        require(store.publish(song.key,1,{},file),"Could not cache offline album fixture");
        store.release(song.key);
    }
}

void CALLBACK moveLengthFirst(HWND view, UINT, UINT_PTR timer, DWORD) {
    KillTimer(view,timer);
    HWND frame=GetActiveWindow();
    verifyDesktop(GetWindowThreadProcessId(frame,nullptr));
    HWND form=FindWindowExW(frame,nullptr,L"#32770",nullptr);
    HWND list=GetDlgItem(form,IDC_COLUMNS);
    std::map<std::wstring,int> states;
    int length=-1, year=-1, writer=-1;
    for (int row=0;row<ListView_GetItemCount(list);++row) {
        wchar_t field[64]{};
        ListView_GetItemText(list,row,0,field,64);
        states[field]=ListView_GetItemState(list,row,LVIS_STATEIMAGEMASK)>>12;
        if (std::wstring_view(field)==L"session writer") writer=row;
        if (std::wstring_view(field)==L"Length") length=row;
        if (std::wstring_view(field)==L"Year") year=row;
    }
    editorChecksMatched=states[L"Artist"]>2 && states[L"Format"]==2 && states[L"BPM"]==1 && states[L"Length"]>2;
    editorChecksMatched &= writer>=0;
    if (year>=0) {
        ListView_SetItemState(list,year,LVIS_SELECTED|LVIS_FOCUSED,LVIS_SELECTED|LVIS_FOCUSED);
        SendMessageW(list,WM_KEYDOWN,VK_SPACE,1);
        editorChecksMatched &= ListView_GetCheckState(list,year)==0;
    }
    if (length>=0) {
        ListView_SetItemState(list,length,LVIS_SELECTED|LVIS_FOCUSED,LVIS_SELECTED|LVIS_FOCUSED);
        for (int i=0;i<length;++i) SendMessageW(form,WM_COMMAND,IDC_MOVE_UP,0);
        editorChecksMatched &= (ListView_GetItemState(list,0,LVIS_STATEIMAGEMASK)>>12)>2;
    }
    SendMessageW(frame,WM_COMMAND,IDOK,0);
}

void CALLBACK pinSessionWriter(HWND view, UINT, UINT_PTR timer, DWORD) {
    KillTimer(view,timer);
    HWND frame=GetActiveWindow();
    verifyDesktop(GetWindowThreadProcessId(frame,nullptr));
    HWND form=FindWindowExW(frame,nullptr,L"#32770",nullptr);
    HWND list=GetDlgItem(form,IDC_COLUMNS);
    for (int row=0;row<ListView_GetItemCount(list);++row) {
        wchar_t name[64]{};
        ListView_GetItemText(list,row,0,name,64);
        if (std::wstring_view(name)!=L"session writer") continue;
        ListView_SetItemState(list,row,LVIS_SELECTED|LVIS_FOCUSED,LVIS_SELECTED|LVIS_FOCUSED);
        if (ListView_GetCheckState(list,row)) SendMessageW(list,WM_KEYDOWN,VK_SPACE,1);
        SendMessageW(list,WM_KEYDOWN,VK_SPACE,1);
        break;
    }
    SendMessageW(frame,WM_COMMAND,IDOK,0);
}

void checkAbout(HWND player) {
    require(IsWindow(toolFrame) && caption(toolFrame)==L"About Tangerine Stream","Missing About window");
    verifyDesktop(GetWindowThreadProcessId(toolFrame,nullptr));
    auto form=GetWindow(toolFrame,GW_CHILD);
    RECT rect{};
    GetClientRect(toolFrame,&rect);
    MoveWindow(form,0,0,rect.right,rect.bottom,TRUE);
    auto tabs=GetDlgItem(form,IDC_ABOUT_TABS), scene=GetDlgItem(form,IDC_ABOUT_SCENE);
    auto version=GetDlgItem(form,IDC_ABOUT_VERSION), history=GetDlgItem(form,IDC_ABOUT_HISTORY);
    require(TabCtrl_GetItemCount(tabs)==3 && TabCtrl_GetCurSel(tabs)==0 &&
            IsWindowVisible(scene) && !IsWindowVisible(history) &&
            caption(version).find(L"Tangerine Stream " TS_VERSION_STRING)==0,"Incorrect initial About page");

    auto checkScene=[&](auto inspect) {
        RECT area{};
        GetClientRect(scene,&area);
        auto dc=CreateCompatibleDC(nullptr);
        BITMAPINFO info{};
        info.bmiHeader={sizeof(BITMAPINFOHEADER),area.right,-area.bottom,1,32,BI_RGB,0,0,0,0,0};
        void* data=nullptr;
        auto bitmap=CreateDIBSection(dc,&info,DIB_RGB_COLORS,&data,nullptr,0);
        auto previous=SelectObject(dc,bitmap);
        bool matches=false;
        if (data) {
            SendMessageW(scene,WM_PRINTCLIENT,reinterpret_cast<WPARAM>(dc),PRF_CLIENT);
            GdiFlush();
            matches=inspect(static_cast<const RGBQUAD*>(data),area.right,area.bottom);
        }
        SelectObject(dc,previous); DeleteObject(bitmap); DeleteDC(dc);
        require(data!=nullptr,"Could not capture the About scene");
        return matches;
    };
    auto waitForColor=[&](auto matches,const char* failure) {
        auto lit=[&](const RGBQUAD* pixels,int width,int height) {
            int count=0;
            for (int y=height/7;y<height/2;y+=5)
                for (int x=width/8;x<width*7/8;x+=5) {
                    auto p=pixels[y*width+x];
                    if (matches(p.rgbRed,p.rgbGreen,p.rgbBlue)) ++count;
                }
            return count>10;
        };
        pumpUntil(failure,[&]{return checkScene(lit);});
    };
    auto amber=[](int r,int g,int b){return r>120 && r>g+40 && b<50;};
    auto blue=[](int r,int g,int b){return b>130 && b>r+105 && g>r+50;};
    auto violet=[](int r,int g,int b){return b>130 && r>g+40 && b>g+85;};
    waitForColor(violet,"Missing initial violet beams on the About logo");
    SendMessageW(scene,BM_CLICK,0,0); waitForColor(amber,"Missing amber backlight");
    SendMessageW(scene,BM_CLICK,0,0); waitForColor(blue,"Missing blue sweep");
    SendMessageW(scene,BM_CLICK,0,0); waitForColor(violet,"The third click did not restore the violet beams");
    SendMessageW(tabs,WM_KEYDOWN,VK_RIGHT,1);
    require(TabCtrl_GetCurSel(tabs)==1 && IsWindowVisible(scene) && !IsWindowVisible(version),
            "Could not switch to Credits");
    auto creditVisible=[](const RGBQUAD* pixels,int width,int height) {
        int letters=0;
        for (int y=height/30;y<height/7;++y)
            for (int x=width*3/8;x<width*5/8;++x) {
                auto p=pixels[y*width+x];
                if (p.rgbRed>110 && p.rgbGreen>110 && p.rgbBlue>110) ++letters;
            }
        return letters>50;
    };
    auto cockpit=[](const RGBQUAD* pixels,int width,int height) {
        auto row=pixels+(height*11/15)*width;
        auto left=row[width/6], right=row[width*5/6];
        return right.rgbGreen>2*right.rgbRed && (playerState==1 ?
            left.rgbRed>2*left.rgbGreen : left.rgbGreen>2*left.rgbRed);
    };
    pumpUntil("Credits did not open in the cockpit",[&]{return checkScene(cockpit);});
    require(checkScene(creditVisible),"Missing credit over the windscreen");
    require(!analyzerRequests,"Credits requested spectrum data from a stopped player");
    int reads=analyzerReads;
    playerState=1;
    pumpUntil("Credits did not start sampling the player",[&]{return analyzerRequests==1 && analyzerReads>reads;});
    playerState=3;
    pumpUntil("Pausing left the analyzer on",[]{return analyzerRequests==0;});
    playerState=1;
    pumpUntil("Credits did not reconnect on resume",[]{return analyzerRequests==1;});
    pumpUntil("The meters did not follow the stereo input",[&]{return checkScene(cockpit);});
    SendMessageW(scene,BM_CLICK,0,0);
    pumpUntil("The credit stayed visible after a click",[&]{return !checkScene(creditVisible);});
    verifyDesktop(GetWindowThreadProcessId(scene,nullptr));
    SendMessageW(scene,WM_LBUTTONDOWN,MK_LBUTTON,MAKELPARAM(16,16));
    SendMessageW(scene,WM_LBUTTONUP,0,MAKELPARAM(16,16));
    SendMessageW(scene,WM_LBUTTONDBLCLK,MK_LBUTTON,MAKELPARAM(16,16));
    SendMessageW(scene,WM_LBUTTONUP,0,MAKELPARAM(16,16));
    pumpUntil("Double-click did not leave the cockpit",[&]{return !checkScene(cockpit);});
    SendMessageW(tabs,WM_KEYDOWN,VK_RIGHT,1);
    require(IsWindowVisible(history) && !IsWindowVisible(scene) &&
            caption(history).find(L"Tangerine Stream " TS_VERSION_STRING)==0,"Missing version history");
    require(!analyzerRequests,"Leaving Credits kept the host analyzer active");
    auto text=FindWindowExW(history,nullptr,WC_EDITW,nullptr);
    require(text && (GetWindowLongPtrW(text,GWL_STYLE)&(ES_READONLY|ES_MULTILINE))==(ES_READONLY|ES_MULTILINE),
            "Version history is not a read-only multiline document");
    verifyDesktop(GetWindowThreadProcessId(text,nullptr));
    require(!((GetWindowLongPtrW(text,GWL_STYLE)|GetWindowLongPtrW(history,GWL_STYLE))&WS_VSCROLL),
            "Version history exposed a Windows scrollbar");
    auto first=[&]{return SendMessageW(text,EM_GETFIRSTVISIBLELINE,0,0);};
    UINT lines=3;
    SystemParametersInfoW(SPI_GETWHEELSCROLLLINES,0,&lines,0);
    SendMessageW(text,WM_MOUSEWHEEL,MAKEWPARAM(0,-WHEEL_DELTA),0);
    require(!lines || first()>0,"Rolling the wheel over Version history did not scroll the text");
    SendMessageW(history,WM_VSCROLL,SB_TOP,0);
    SendMessageW(text,WM_KEYDOWN,VK_NEXT,1);
    require(first()>0,"Page Down did not advance Version history");
    SendMessageW(history,WM_VSCROLL,SB_TOP,0);
    RECT pane{};
    GetClientRect(history,&pane);
    const int arrow=MulDiv(16,windowDpi(history),96);
    const int x=pane.right-arrow/2;
    auto press=[&](int y){
        SendMessageW(history,WM_LBUTTONDOWN,MK_LBUTTON,MAKELPARAM(x,y));
    };
    auto release=[&](int y){
        SendMessageW(history,WM_LBUTTONUP,0,MAKELPARAM(x,y));
    };
    press(pane.bottom-arrow/2);
    release(pane.bottom-arrow/2);
    require(first()==1,"The Wasabi down arrow did not scroll one line");
    press(arrow+arrow/2);
    SendMessageW(history,WM_MOUSEMOVE,MK_LBUTTON,MAKELPARAM(x,pane.bottom/2));
    release(pane.bottom/2);
    require(first()>1 && GetCapture()!=history,"Dragging the Version history thumb failed");
    SendMessageW(text,EM_SETSEL,4,31);
    int oldLines=int(SendMessageW(text,EM_GETLINECOUNT,0,0));
    MoveWindow(form,0,0,rect.right/2,rect.bottom,TRUE);
    require(SendMessageW(text,EM_GETLINECOUNT,0,0)>oldLines &&
            SendMessageW(text,EM_GETSEL,0,0)==MAKELONG(4,31),"Rewrapping Version history lost the text selection");
    MoveWindow(form,0,0,rect.right,rect.bottom,TRUE);
    playerState=0;
    SendMessageW(form,WM_CLOSE,0,0);
    require(!IsWindowVisible(toolFrame),"Closing About left its frame visible");
    HWND original=toolFrame;
    require(SendMessageW(player,aboutMessage(),0,0) && original==toolFrame && IsWindowVisible(toolFrame) &&
            TabCtrl_GetCurSel(tabs)==0 && IsWindowVisible(scene),
            "Input About did not reopen the same window");
    waitForColor(violet,"Reopening About did not start with the violet beams");
    DestroyWindow(toolFrame);
    toolFrame=nullptr;
    std::cout<<"PASS About: logo cycle, Credits playback, stereo cockpit, history, close, and reopen at "<<windowDpi(player)<<" DPI"<<std::endl;
}

void checkLayout(winampMediaLibraryPlugin* plugin, HWND library) {
    HWND view=reinterpret_cast<HWND>(plugin->MessageProc(ML_MSG_TREE_ONCREATEVIEW,albumsNavigationId,
                                                         reinterpret_cast<INT_PTR>(library),0));
    require(IsWindow(view),"Could not open Albums");
    verifyDesktop(GetWindowThreadProcessId(view,nullptr));
    const int dpi=windowDpi(view);
    auto resize=[&](int w,int h) {
        SetWindowPos(view,nullptr,0,0,MulDiv(w,dpi,96),MulDiv(h,dpi,96),SWP_NOACTIVATE|SWP_NOZORDER|SWP_SHOWWINDOW);
    };
    auto albums=GetDlgItem(view,IDC_TRACKS), tracks=GetDlgItem(view,IDC_RESULTS);
    auto picker=GetDlgItem(view,IDC_CHOOSE_COLUMNS+1);
    auto menu=[&](const wchar_t* label) {
        menuChoice=label;
        SendDlgItemMessageW(view,IDC_VIEW_OPTIONS,BM_CLICK,0,0);
    };
    auto headers=[&] {
        std::map<std::wstring,int> widths;
        for (int i=0;i<Header_GetItemCount(ListView_GetHeader(tracks));++i) {
            wchar_t text[128]{};
            LVCOLUMNW col{};
            col.mask=LVCF_TEXT;
            col.pszText=text;
            col.cchTextMax=128;
            ListView_GetColumn(tracks,i,&col);
            widths.emplace(text,ListView_GetColumnWidth(tracks,i));
        }
        return widths;
    };
    resize(1050,290);
    pumpUntil("The first Albums page did not arrive",[&] {return ListView_GetItemCount(albums)==3;});
    require(!IsWindowVisible(tracks),"The compact Albums view split the pane");
    menu(L"&About Tangerine Stream...");
    checkAbout(plugin->hwndWinampParent);
    auto dropAlbum=[&](HWND control,int row,const std::vector<std::wstring>& expected) {
        verifyDesktop(GetWindowThreadProcessId(control,nullptr));
        droppedTitles.clear();
        NMLISTVIEW drag{};
        drag.hdr={control,static_cast<UINT_PTR>(GetDlgCtrlID(control)),LVN_BEGINDRAG};
        drag.iItem=row;
        SendMessageW(view,WM_NOTIFY,drag.hdr.idFrom,reinterpret_cast<LPARAM>(&drag));
        require(GetCapture()==view,"The album did not start dragging");
        SendMessageW(view,WM_LBUTTONUP,0,MAKELPARAM(10,10));
        pumpUntil("The playlist did not receive the album",[]{return !droppedTitles.empty();});
        require(droppedTitles==expected,
                "The playlist received the album out of disc and track order");
    };
    // The remix credit and title exceed MAX_PATH under the disposable profile.
    dropAlbum(albums,1,{L"Work It Out",L"Work It Out (Extended Instrumental Mix)"});
    const std::vector<std::wstring> intros{L"! Intro 4",L"! Intro 2",L"! Intro 3",L"! Intro 1"};
    dropAlbum(albums,2,intros);
    resize(1050,1600);
    require(IsWindowVisible(tracks) && IsWindowVisible(picker),"Roomy Albums did not show the track list and column picker");
    auto select=[&](int index) {
        ListView_SetItemState(albums,-1,0,LVIS_SELECTED|LVIS_FOCUSED);
        ListView_SetItemState(albums,index,LVIS_SELECTED|LVIS_FOCUSED,LVIS_SELECTED|LVIS_FOCUSED);
        pumpUntil("Missing selected album tracks",[&] {return ListView_GetItemCount(tracks)==index+1;});
    };
    select(0);
    NMLVCUSTOMDRAW missingRow{};
    missingRow.nmcd.hdr={tracks,IDC_RESULTS,NM_CUSTOMDRAW};
    missingRow.nmcd.dwDrawStage=CDDS_ITEMPREPAINT;
    ListView_SetItemState(tracks,0,0,LVIS_SELECTED);
    require(SendMessageW(view,WM_NOTIFY,IDC_RESULTS,reinterpret_cast<LPARAM>(&missingRow))==CDRF_NEWFONT &&
            missingRow.clrText==GetSysColor(COLOR_GRAYTEXT),"The missing album track was not dimmed");
    HWND label=GetDlgItem(view,IDC_COLUMN_CAPTION+1);
    auto rect=[](HWND child) {RECT box{}; GetWindowRect(child,&box); return box;};
    auto header=ListView_GetHeader(tracks);
    const auto heading=rect(header);
    const auto albumName=rect(label), button=rect(picker);
    require(caption(label)==L"&TWICE" && albumName.top==heading.top && button.top==heading.top &&
            albumName.right<=button.left && button.bottom<=heading.bottom,
            "The album name and column picker did not share the native header");
    RECT lastField{};
    require(Header_GetItemRect(header,Header_GetItemCount(header)-1,&lastField),
            "Could not locate the last track column");
    MapWindowPoints(header,nullptr,reinterpret_cast<POINT*>(&lastField),2);
    require(albumName.left==lastField.right,"A gap separates the last column from the album caption");
    auto textPixels=[&](UINT cueState) {
        SendMessageW(view,WM_CHANGEUISTATE,MAKEWPARAM(cueState,UISF_HIDEACCEL),0);
        const int width=albumName.right-albumName.left, height=albumName.bottom-albumName.top;
        HDC screen=GetDC(label), dc=CreateCompatibleDC(screen);
        HBITMAP bitmap=CreateCompatibleBitmap(screen,width,height);
        auto previous=SelectObject(dc,bitmap);
        SendMessageW(label,WM_PRINTCLIENT,reinterpret_cast<WPARAM>(dc),PRF_CLIENT);
        std::vector<COLORREF> pixels;
        for (int y=0;y<height;++y) for (int x=0;x<width;++x) pixels.push_back(GetPixel(dc,x,y));
        SelectObject(dc,previous); DeleteObject(bitmap); DeleteDC(dc); ReleaseDC(label,screen);
        return pixels;
    };
    const auto hidden=textPixels(UIS_SET);
    require(std::any_of(hidden.begin(),hidden.end(),[&](auto p){return p!=hidden.front();}),"The captured album caption is blank");
    require(hidden==textPixels(UIS_CLEAR),
            "Revealing Alt-key cues changed the rendered album name");
    SetWindowTextW(label,L"TWICE");
    require(hidden!=textPixels(UIS_CLEAR),"The caption dropped the literal ampersand");
    SetWindowTextW(label,L"&TWICE");
    const auto first=headers();
    require(first.count(L"Year") && first.at(L"Year")>=ListView_GetStringWidth(tracks,L"2026-12-01 / 2031"),
            "The initial Year column clipped a compound date");
    require(first.count(L"Artist") && first.count(L"Track") && first.count(L"Genre") && first.count(L"Format") &&
            first.count(L"Disc") && !first.count(L"Album") && !first.count(L"Album artist"),
            "Album headers lost server disc tags or repeated the album or artist credit");
    auto cellText=[&](const wchar_t* column, int row=0) {
        for (int i=0;i<Header_GetItemCount(ListView_GetHeader(tracks));++i) {
            wchar_t name[64]{},value[256]{};
            LVCOLUMNW field{};
            field.mask=LVCF_TEXT; field.pszText=name; field.cchTextMax=64;
            ListView_GetColumn(tracks,i,&field);
            if (std::wstring_view(name)!=column) continue;
            ListView_GetItemText(tracks,row,i,value,256);
            return std::wstring(value);
        }
        throw Error("Missing test column");
    };
    require(cellText(L"Disc").empty(),"The album acquired a disc number from a different record");
    require(cellText(L"Year")==L"2026-12-01 / 2031","The Year column lost a distinct year or repeated a full date's year");
    SYSTEMTIME utc{2026,12,0,5,0,30}, local{};
    wchar_t shortDate[128]{};
    require(SystemTimeToTzSpecificLocalTime(nullptr,&utc,&local) &&
            GetDateFormatW(LOCALE_USER_DEFAULT,DATE_SHORTDATE,&local,nullptr,shortDate,128) &&
            cellText(L"Date Added")==shortDate,"Date Added did not use the local Windows short date");
    resize(240,1600);
    const auto narrowAlbum=headers();
    require(narrowAlbum.count(L"Title") && narrowAlbum.count(L"Artist") && !narrowAlbum.count(L"Format") &&
            narrowAlbum.at(L"Artist")<first.at(L"Artist"),"Narrow album lost the artist to secondary metadata");
    resize(1050,1600);
    require(headers()==first,"Widening the album did not restore its measured columns");
    select(1);
    require(cellText(L"Year")==L"2026","The Year column kept an exact duplicate year");
    require(cellText(L"Disc")==L"1" && cellText(L"Track")==L"1" && cellText(L"Track",1)==L"10",
            "The native track table lost the tens digit of a track numbered from 101");
    require(rect(picker).bottom<=rect(ListView_GetHeader(tracks)).top,"Long album name overlapped the columns");
    const auto second=headers();
    for (const auto* field : {L"Title",L"Artist"})
        require(second.at(field)>first.at(field) &&
                second.at(field)>=ListView_GetStringWidth(tracks,cellText(field,1).c_str())+MulDiv(8,dpi,96),
                "The next album clipped a remix title or a performer credit");
    require(!second.count(L"Date Added"),"The next album inherited an empty Date Added column");
    select(0);
    require(headers()==first,"Returning to the short album did not restore its columns");
    select(1);
    menuChoice=L"Automatically show and hide columns";
    SendMessageW(picker,BM_CLICK,0,0);
    require(mutedChecks.at(L"Artist") && !mutedChecks.at(menuChoice),"The popup did not distinguish automatically visible fields");
    select(0);
    require(headers()==second,"A new album changed manually fixed columns");
    resize(260,1600);
    require(headers().size()==second.size(),"The column menu did not freeze visible fields");
    SendMessageW(header,WM_CONTEXTMENU,reinterpret_cast<WPARAM>(header),MAKELPARAM(-1,-1));
    require(!mutedChecks.at(L"Artist") && headers().size()<second.size(),"Manual checkmarks or restored automatic sizing failed");
    resize(1050,1600);
    require(headers()==first,"Resuming automatic columns did not measure the current album");
    menu(L"Album covers");
    require(!IsWindowVisible(tracks),"Explicit covers still showed tracks");
    resize(1050,290);
    menu(L"Album covers with track list");
    require(IsWindowVisible(tracks),"Explicit split did not fit a small window");
    menu(L"Automatic album layout");
    require(!IsWindowVisible(tracks),"Automatic layout did not restore the compact view");
    menu(L"Undo album layout change");
    require(IsWindowVisible(tracks),"Undo did not restore the explicit split");
    menu(L"Automatic album layout");
    resize(950,760);
    require(IsWindowVisible(tracks),"Traditional view did not use the space for tracks");
    menu(L"Touch");
    require(!IsWindowVisible(tracks),"Automatic split ignored Touch row heights");
    resize(950,1600);
    require(IsWindowVisible(tracks),"Roomy Touch view did not show tracks");
    select(0);
    require(rect(picker).top==rect(ListView_GetHeader(tracks)).top,"Touch controls did not share a roomy header");
    RECT hit{};
    GetWindowRect(picker,&hit);
    require(hit.right-hit.left>=MulDiv(48,dpi,96) && hit.bottom-hit.top>=MulDiv(48,dpi,96),
            "Touch column picker was too small");
    const int titleWidth=headers().at(L"Title")+MulDiv(40,dpi,96);
    for (int i=0;i<Header_GetItemCount(ListView_GetHeader(tracks));++i) {
        wchar_t name[64]{};
        LVCOLUMNW col{};
        col.mask=LVCF_TEXT; col.pszText=name; col.cchTextMax=64;
        ListView_GetColumn(tracks,i,&col);
        if (std::wstring_view(name)==L"Title") ListView_SetColumnWidth(tracks,i,titleWidth);
    }
    select(1);
    require(headers().at(L"Title")==titleWidth,"Changing albums discarded a manually adjusted width");
    menu(L"Filtered View");
    auto albumFilter=GetDlgItem(view,IDC_FILTER_FIRST);
    pumpUntil("Missing album filter rows",[&]{return ListView_GetItemCount(albumFilter)==4;});
    dropAlbum(albumFilter,3,intros);
    DestroyWindow(view);
    view=reinterpret_cast<HWND>(plugin->MessageProc(ML_MSG_TREE_ONCREATEVIEW,tracksNavigationId,
                                                    reinterpret_cast<INT_PTR>(library),0));
    require(IsWindow(view),"Could not open Tracks");
    verifyDesktop(GetWindowThreadProcessId(view,nullptr));
    tracks=GetDlgItem(view,IDC_TRACKS);
    resize(1600,760);
    pumpUntil("Missing mixed track fixture",[&] {return ListView_GetItemCount(tracks)==153;});
    auto previous=headers();
    require(previous.count(L"Artist") && previous.count(L"Album") && previous.count(L"Format") && !previous.count(L"BPM"),
            "The wide Tracks table lost mixed-album credits or added tempo without a request");
    ListView_EnsureVisible(tracks,152,FALSE);
    require(headers()==previous,"Scrolling changed automatic columns");
    for (int width=1000;width>=120;width-=20) {
        resize(width,760);
        const auto current=headers();
        for (const auto& field : current)
            require(previous.count(field.first),"Shrinking introduced a lower-priority column");
        if (current.count(L"Format"))
            require(current.count(L"Genre") && current.count(L"Year"),"Format outlasted genre or year");
        if (current.count(L"Date Added")) require(current.count(L"Format"),"Date Added outlasted format");
        if (current.count(L"Year")) require(current.count(L"Disc"),"Year outlasted a server's tagged disc");
        if (current.count(L"Year") || current.count(L"Genre"))
            require(current.count(L"Album") && current.count(L"Artist"),"Track metadata displaced identifying credits");
        if (width==360) require(current.count(L"Album") && current.count(L"Artist"),"Long credits could not share a narrow table");
        if (width==240) require(current.count(L"Artist") && !current.count(L"Album"),"Artist lost priority as Tracks narrowed");
        previous=current;
    }
    require(previous.size()==1 && previous.count(L"Title"),"The narrowest Tracks table did not retain its title");
    picker=GetDlgItem(view,IDC_CHOOSE_COLUMNS);
    menuChoice=L"Format";
    SendMessageW(picker,BM_CLICK,0,0);
    require(headers().count(L"Format"),"An explicitly chosen format did not survive the narrow layout");
    resize(1600,760);
    menuChoice=L"Genre";
    SendMessageW(picker,BM_CLICK,0,0);
    resize(240,760);
    resize(1600,760);
    require(!headers().count(L"Genre"),"Widening restored an explicitly hidden genre");
    menuChoice=L"BPM";
    SendDlgItemMessageW(view,IDC_SORT_MENU,BM_CLICK,0,0);
    pumpUntil("The tempo sort did not show tagged BPM values first",[&] {
        return headers().count(L"BPM") && cellText(L"BPM")==L"120.5" && cellText(L"BPM",1)==L"120.25";
    });
    for (int row=2;row<ListView_GetItemCount(tracks);++row)
        require(cellText(L"BPM",row).empty(),"An unknown tempo appeared in the track list");
    menuChoice=L"Name";
    SendDlgItemMessageW(view,IDC_SORT_MENU,BM_CLICK,0,0);
    pumpUntil("BPM remained automatic after leaving the tempo sort",[&] {return !headers().count(L"BPM");});
    require(SetTimer(view,45,100,moveLengthFirst)!=0,"Could not schedule the column editor check");
    SendMessageW(view,WM_COMMAND,IDC_EDIT_COLUMNS,0);
    require(editorChecksMatched,"The editor did not preserve automatic, explicit, and unchecked states while reordering");
    DestroyWindow(view);
    view=reinterpret_cast<HWND>(plugin->MessageProc(ML_MSG_TREE_ONCREATEVIEW,tracksNavigationId,
                                                    reinterpret_cast<INT_PTR>(library),0));
    tracks=GetDlgItem(view,IDC_TRACKS);
    picker=GetDlgItem(view,IDC_CHOOSE_COLUMNS);
    resize(245,760);
    pumpUntil("Reopened Tracks did not load",[&] {return ListView_GetItemCount(tracks)==153;});
    wchar_t firstHeading[64]{};
    LVCOLUMNW column{};
    column.mask=LVCF_TEXT; column.pszText=firstHeading; column.cchTextMax=64;
    ListView_GetColumn(tracks,0,&column);
    require(std::wstring_view(firstHeading)==L"Length" && !headers().count(L"Album") && headers().count(L"Format"),
            "Reopening the pane lost its automatic admission priority or pinned format");
    resize(1600,760);
    require(!headers().count(L"Year"),"The editor did not save the automatic column unchecked with Space");
    menuChoice=L"BPM";
    SendMessageW(picker,BM_CLICK,0,0);
    require(mutedChecks.at(L"Length") && !mutedChecks.at(L"Format"),"The popup lost automatic or explicit checkmarks");
    require(headers().count(L"BPM"),"The column picker did not show BPM");
    auto search=[&](const wchar_t* query) {
        SetDlgItemTextW(view,IDC_QUERY,query);
        SendMessageW(view,WM_COMMAND,IDC_SEARCH,0);
        pumpUntil("The filtered tracks did not arrive",[&] {
            return ListView_GetItemCount(tracks)==1 && cellText(L"Title").find(query)!=std::wstring::npos;
        });
        return headers();
    };
    require(SetTimer(view,45,100,pinSessionWriter)!=0,"Could not schedule custom tag selection");
    SendMessageW(view,WM_COMMAND,IDC_EDIT_COLUMNS,0);
    DestroyWindow(view);
    view=reinterpret_cast<HWND>(plugin->MessageProc(ML_MSG_TREE_ONCREATEVIEW,tracksNavigationId,
                                                    reinterpret_cast<INT_PTR>(library),0));
    tracks=GetDlgItem(view,IDC_TRACKS);
    resize(1600,760);
    pumpUntil("Saved custom column did not load",[&] {return ListView_GetItemCount(tracks)==153;});
    require(headers().count(L"session writer"),"The custom tag chosen in Edit Columns was lost on reopening");
    menuChoice=L"session writer";
    SendDlgItemMessageW(view,IDC_SORT_MENU,BM_CLICK,0,0);
    pumpUntil("Sorting by a custom tag did not show the tagged track first",[&] {
        return cellText(L"session writer")==L"AC/DC / Second Writer" && cellText(L"Title")==L"! Intro 150";
    });
    const auto remix=search(L"Extended Instrumental Mix");
    const auto single=search(L"Short title");
    require(remix.at(L"Title")>single.at(L"Title") && !remix.count(L"Date Added") && single.count(L"Date Added"),
            "A new search reused the previous track widths or visible metadata");
    DestroyWindow(view);
    std::cout<<"PASS Albums and Tracks at "<<dpi<<" DPI: album refits, compound Year, scrolling, resizing, and column overrides"<<std::endl;
}

void seedFilenames(const fs::path& directory) {
    Store store(directory);
    std::vector<Server> accounts(1);
    auto& server=accounts.front();
    server.name="Filename fixture";
    server.url=Loopback{false}.origin(1);
    server.user=server.password="fixture";
    store.saveProfiles(accounts,128,false);
    store.setOfflineMode(true);
    BrowsePage tracks;
    auto song=[&](std::string stem) -> Track& {
        auto& t=tracks.tracks.emplace_back();
        t.id=std::to_string(tracks.tracks.size());
        t.server=server.id;
        t.suffix="flac";
        t.metadata.tags["path"]="Archive - transfers/CD2/"+stem+".flac";
        t.metadata.tags["filenameTitle"]="1";
        t.title=std::move(stem);
        return t;
    };
    for (int i=0;i<132;++i) song("Half-Life - Set A - Two-Part Take "+std::to_string(i));
    song("ZZZ Take"); // Past the measured screen, this single row vetoes the split.
    song(utf8(L"Jay-Z \u2013 Duet"));
    song(utf8(L"One \u2014 Two \u2014 Three \u2014 Quartet"));
    song("Band - EP - Mixed Trio");
    song("Singer - Mixed Pair");
    song("Other - Tagged companion");
    song("Singer - Tagged").artist="Actual credit";
    song("Bare-Hyphen");
    song("Empty -  - Piece");
    auto& literal=song("Title from file - Exact stem");
    literal.metadata.tags.erase("filenameTitle");
    auto& tagged=song("Different - Filename");
    tagged.metadata.tags.erase("filenameTitle");
    tagged.title="Different - Real title";
    store.rememberPage(server.id,{BrowseKind::tracks,{},{}},true,0,tracks);
    store.saveViewSettings(BrowseKind::tracks,{{"columnPriority.tracks","album,name,artist,albumArtist,format"}});
}

void checkFilenames(winampMediaLibraryPlugin* plugin, HWND library) {
    HWND view=reinterpret_cast<HWND>(plugin->MessageProc(ML_MSG_TREE_ONCREATEVIEW,tracksNavigationId,
                                                         reinterpret_cast<INT_PTR>(library),0));
    require(IsWindow(view),"Could not open the filename fixture");
    verifyDesktop(GetWindowThreadProcessId(view,nullptr));
    const int dpi=windowDpi(view);
    SetWindowPos(view,nullptr,0,0,MulDiv(1080,dpi,96),MulDiv(560,dpi,96),SWP_NOACTIVATE|SWP_NOZORDER|SWP_SHOWWINDOW);
    const auto list=GetDlgItem(view,IDC_TRACKS);
    auto search=[&](const wchar_t* query,int count) {
        SetDlgItemTextW(view,IDC_QUERY,query);
        SendMessageW(view,WM_COMMAND,IDC_SEARCH,0);
        pumpUntil("Filename search did not finish",[&]{return ListView_GetItemCount(list)==count;});
    };
    auto cells=[&](int row, bool anonymous) {
        std::vector<std::wstring> values;
        for (int i=0;i<Header_GetItemCount(ListView_GetHeader(list));++i) {
            wchar_t label[64]{}, value[128]{};
            LVCOLUMNW column{};
            column.mask=LVCF_TEXT; column.pszText=label; column.cchTextMax=64;
            ListView_GetColumn(list,i,&column);
            if (anonymous ? label[0]!=0 : std::wstring_view(label)!=L"Title") continue;
            ListView_GetItemText(list,row,i,value,128);
            values.emplace_back(value);
            require(ListView_GetColumnWidth(list,i)>=ListView_GetStringWidth(list,value),"Filename text was clipped");
        }
        return values;
    };
    search(L"Take",133);
    require(cells(0,true).empty(),"An unsplit filename below the first screen was overlooked");
    search(L"Two-Part Take",132);
    auto parts=cells(0,true);
    require(parts.size()==3 && parts[0]==L"Set A" && parts[1].find(L"Two-Part Take ")==0 && parts[2]==L"Half-Life",
            "Three anonymous columns did not follow the saved Album, Title, Artist order");
    const auto picker=GetDlgItem(view,IDC_CHOOSE_COLUMNS);
    menuChoice=L"Automatically show and hide columns";
    SendMessageW(picker,BM_CLICK,0,0);
    require(cells(0,true).empty() && cells(0,false).at(0).find(L"Half-Life - Set A - Two-Part Take ")==0,
            "Manual columns lost the complete filename");
    SendMessageW(picker,BM_CLICK,0,0);
    require(cells(0,true)==parts,"Restoring automatic columns lost the split");
    auto expect=[&](const wchar_t* query,bool anonymous,std::vector<std::wstring> expected) {
        search(query,1);
        pumpUntil("Unexpected filename cells",[&]{return cells(0,anonymous)==expected;});
    };
    expect(L"Duet",true,{L"Jay-Z",L"Duet"});
    expect(L"Quartet",true,{L"One",L"Two",L"Three",L"Quartet"});
    search(L"Mixed",2);
    require(cells(0,true)==std::vector<std::wstring>{L"EP",L"Mixed Trio",L"Band"} &&
            cells(1,true)==std::vector<std::wstring>{L"",L"Mixed Pair",L"Singer"},
            "Different part counts did not keep both titles in the same blank column");
    search(L"Tagged",2);
    pumpUntil("A partly tagged view acquired anonymous columns",[&] {
        return cells(0,true).empty() && cells(1,false)==std::vector<std::wstring>{L"Singer - Tagged"};
    });
    expect(L"Bare-Hyphen",false,{L"Bare-Hyphen"});
    expect(L"Empty",false,{L"Empty -  - Piece"});
    expect(L"Exact stem",true,{L"Title from file",L"Exact stem"});
    expect(L"Real title",false,{L"Different - Real title"});
    DestroyWindow(view);
    std::cout<<"PASS filename-only columns at "<<dpi<<" DPI: complete result, blank headings, saved order, and manual mode"<<std::endl;
}

void checkStations(winampMediaLibraryPlugin* plugin,HWND library,const Server& account) {
    require(radioNavigationIds.size()==1,"Expected one Internet Radio row per server");
    auto view=reinterpret_cast<HWND>(plugin->MessageProc(ML_MSG_TREE_ONCREATEVIEW,radioNavigationIds.front(),
                                                        reinterpret_cast<INT_PTR>(library),0));
    require(IsWindow(view) && GetParent(view)==library,"Internet Radio did not open in the Media Library");
    verifyDesktop(GetWindowThreadProcessId(view,nullptr));
    const int dpi=windowDpi(view);
    SetWindowPos(library,nullptr,0,0,MulDiv(760,dpi,96),MulDiv(480,dpi,96),SWP_NOACTIVATE|SWP_NOZORDER);
    SetWindowPos(view,nullptr,0,0,MulDiv(680,dpi,96),MulDiv(310,dpi,96),SWP_NOACTIVATE|SWP_NOZORDER|SWP_SHOWWINDOW);
    auto list=GetDlgItem(view,IDC_TRACKS);
    auto waitForStation=[&] {
        pumpUntil("The playable station did not appear",[&] {return ListView_GetItemCount(list)==1;});
    };
    waitForStation();
    require(Header_GetItemCount(ListView_GetHeader(list))==2 && !IsWindowVisible(GetDlgItem(view,IDC_OPEN)) &&
            !IsWindowVisible(GetDlgItem(view,IDC_CACHE_MENU)) && !IsWindowEnabled(GetDlgItem(view,IDC_PLAY)),
            "Station list has music-only controls or missing columns");
    SetDlgItemTextW(view,IDC_QUERY,L"no such station");
    pumpUntil("Station search did not filter the list",[&] {return ListView_GetItemCount(list)==0;});
    SetDlgItemTextW(view,IDC_QUERY,L"sound");
    waitForStation();
    ListView_SetItemState(list,0,LVIS_SELECTED|LVIS_FOCUSED,LVIS_SELECTED|LVIS_FOCUSED);
    pumpUntil("Selecting the station did not enable playback",[&] {return IsWindowEnabled(GetDlgItem(view,IDC_PLAY));});
    queuedFiles.clear(); queuedTitles.clear(); starts=0;
    SendDlgItemMessageW(view,IDC_ENQUEUE,BM_CLICK,0,0);
    const auto url=wide(account.url+"/station.wav?channel=1&quality=full");
    require(queuedFiles==std::vector<std::wstring>{url} && queuedTitles==std::vector<std::wstring>{L"Signal & Sound"} &&
            !starts,"Enqueue did not pass the direct stream and title to the player");
    SendDlgItemMessageW(view,IDC_PLAY,BM_CLICK,0,0);
    require(starts==1 && queuedFiles==std::vector<std::wstring>{url},"Play did not replace the queue and start the station");
    SendMessageW(view,WM_COMMAND,IDC_OFFLINE,0);
    require(!ListView_GetItemCount(list) && !IsWindowEnabled(GetDlgItem(view,IDC_PLAY)) &&
            caption(GetDlgItem(view,IDC_STATUS)).find(L"offline")!=std::wstring::npos,"Stations stayed playable offline");
    SendMessageW(view,WM_COMMAND,IDC_OFFLINE,0);
    waitForStation();
    SendMessageW(view,WM_COMMAND,IDC_SEARCH,0);
    DestroyWindow(view);
    std::cout<<"PASS Internet Radio at "<<dpi<<" DPI: navigation, search, enqueue, play, offline, and leave during refresh"<<std::endl;
}

void runOnDesktop(HDESK desktop,LibraryCheck check,const Server* radioAccount) {
    require(SetThreadDesktop(desktop)!=FALSE,"Could not enter the private desktop");
    verifyDesktop(GetCurrentThreadId());
    BYTE keyboard[256]{};
    require(SetKeyboardState(keyboard)!=FALSE,"Could not initialize test thread key state");
    const auto directory=fs::path(profile)/L"Plugins"/L"Tangerine Stream";
    fs::create_directories(directory);
    radioNavigationIds.clear();
    if (check==LibraryCheck::missingTable) {
        { Store store(directory); }
        Database db(directory/L"library.sqlite3",SQLITE_OPEN_READWRITE);
        db.exec("DROP TABLE server_libraries");
    } else if (check==LibraryCheck::recovery) makeFutureLibrary(directory/L"library.sqlite3",nullptr);
    else if (check==LibraryCheck::layout) seedAlbums(directory);
    else if (check==LibraryCheck::filenames) seedFilenames(directory);
    else if (check==LibraryCheck::radio) {
        Store store(directory);
        auto account=*radioAccount;
        account.id=0;
        std::vector<Server> accounts{account};
        store.saveProfiles(accounts,128,false);
    } else seedJump(directory);
    auto module=GetModuleHandleW(nullptr);
    WNDCLASSW wc{};
    wc.hInstance=module;wc.lpfnWndProc=hostProc;wc.lpszClassName=L"TangerineTestPlayer";
    require(RegisterClassW(&wc)!=0,"Could not register the test window class");
    auto window=[&] {
        return CreateWindowExW(0,wc.lpszClassName,L"",WS_OVERLAPPEDWINDOW,0,0,760,480,nullptr,nullptr,module,nullptr);
    };
    HWND player=window(),library=window();
    require(player && library,"Could not create test host windows");
    verifyDesktop(GetWindowThreadProcessId(library,nullptr));
    ShowWindow(library,SW_SHOWNOACTIVATE);
    wchar_t exe[MAX_PATH]{};
    require(GetModuleFileNameW(nullptr,exe,MAX_PATH)<MAX_PATH,"Test executable path too long");
    auto dllPath=fs::path(exe).parent_path()/L"ml_tangerinestream.dll";
    auto dll=LoadLibraryW(dllPath.c_str());
    if (!dll) {
        const DWORD error=GetLastError();
        throw Error("Could not load "+utf8(dllPath.wstring())+" (Windows error "+std::to_string(error)+")");
    }
    auto entry=reinterpret_cast<winampMediaLibraryPlugin*(__cdecl*)()>(GetProcAddress(dll,"winampGetMediaLibraryPlugin"));
    require(entry!=nullptr,"Missing Media Library entry point");
    auto plugin=entry();
    plugin->hwndWinampParent=player;plugin->hwndLibraryParent=library;plugin->hDllInstance=dll;
    require(plugin->init()==0,"Plug-in initialization failed");
    try {
        if (check==LibraryCheck::recovery || check==LibraryCheck::missingTable) {
            auto view=reinterpret_cast<HWND>(plugin->MessageProc(ML_MSG_TREE_ONCREATEVIEW,nextNavigationId,
                                             reinterpret_cast<INT_PTR>(library),0));
            require(IsWindow(view),"Missing recovery view");
            verifyDesktop(GetWindowThreadProcessId(view,nullptr));
            ShowWindow(view,SW_SHOWNOACTIVATE);
            auto label=GetDlgItem(view,IDC_RECOVERY_MESSAGE);
            std::wistringstream words(caption(label));
            std::wstring word,message;
            while (words>>word) message+=word+L" ";
            require(IsWindowVisible(label) && IsWindowVisible(GetDlgItem(view,IDC_SEPARATE_LIBRARY)) &&
                    !fs::exists(directory/Store::separateLibraryDirectory),"Missing library recovery choice");
            if (check==LibraryCheck::missingTable)
                require(message.find(L"database layout")!=message.npos && message.find(L"newer version")==message.npos &&
                        message.find(L"server_libraries")==message.npos,"Incorrect missing-table recovery display");
            else
                require(message.find(L"has pending listens")!=message.npos && message.find(L"to submit them")!=message.npos,
                        "Incorrect pending-listen recovery display");
            DestroyWindow(view);
            std::cout<<"PASS recovery view: "<<(check==LibraryCheck::missingTable ? "missing critical table" : "future library with pending listens")<<std::endl;
        } else if (check==LibraryCheck::layout) checkLayout(plugin,library);
        else if (check==LibraryCheck::radio) checkStations(plugin,library,*radioAccount);
        else if (check==LibraryCheck::filenames) checkFilenames(plugin,library);
        else checkJump(player,library,module);
    } catch (...) {plugin->quit();throw;}
    plugin->quit();
    FreeLibrary(dll);
    DestroyWindow(library);DestroyWindow(player);
    UnregisterClassW(wc.lpszClassName,module);
}
}
void runPrivateCheck(LibraryCheck check, HANDLE dpiContext, const tangerine::Server* radioAccount=nullptr) {
    desktopName=L"TangerineTest-"+tangerine::wide(tangerine::randomHex());
    profile=(fs::temp_directory_path()/desktopName).wstring();
    HDESK desktop=CreateDesktopW(desktopName.c_str(),nullptr,nullptr,0,GENERIC_ALL,nullptr);
    require(desktop!=nullptr,"Could not create a private desktop for the UI test");
    std::exception_ptr error;
    std::thread worker([&] {
        try {
            using SetContext=HANDLE (WINAPI*)(HANDLE);
            auto setContext=reinterpret_cast<SetContext>(reinterpret_cast<void*>(
                GetProcAddress(GetModuleHandleW(L"user32.dll"),"SetThreadDpiAwarenessContext")));
            if (dpiContext && setContext) setContext(dpiContext);
            runOnDesktop(desktop,check,radioAccount);
        } catch (...) {error=std::current_exception();}
    });
    worker.join();
    CloseDesktop(desktop);
    if (error) std::rethrow_exception(error);
}
void checkRadioUI(const tangerine::Server& account) {
    for (auto dpi : {DPI_AWARENESS_CONTEXT_UNAWARE,DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2})
        runPrivateCheck(LibraryCheck::radio,dpi,&account);
}
void checkPlayerUI(LibraryCheck check) {
    if (check==LibraryCheck::layout) {
        for (auto dpi : {DPI_AWARENESS_CONTEXT_UNAWARE,DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2}) {
            runPrivateCheck(check,dpi);
            runPrivateCheck(LibraryCheck::filenames,dpi);
        }
    } else {
        runPrivateCheck(check,nullptr);
        if (check==LibraryCheck::recovery) runPrivateCheck(LibraryCheck::missingTable,nullptr);
    }
}

}
