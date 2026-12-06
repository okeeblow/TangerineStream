#include "demo.hpp"
#include "host/ml_sdk.hpp"
#include "resources/resources.h"
#include "storage/store.hpp"
#include <sstream>
#include <thread>

namespace demo {
namespace {
namespace fs=std::filesystem;
using namespace tangerine;
constexpr int queryId=1206, playlistId=1122, jumpId=4918, modeId=4933, resultsId=0x7155;
std::wstring profile, desktopName, menuChoice;
UINT_PTR nextNavigationId=40;
int nativeQueries=0;
bool jumpRequested=false;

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

LRESULT CALLBACK hostProc(HWND window,UINT msg,WPARAM w,LPARAM l) {
    if (msg==WM_COMMAND && LOWORD(w)==40194) {
        jumpRequested=true;
        return 0;
    }
    if (msg==WM_WA_IPC) {
        if (l==1335) return reinterpret_cast<LRESULT>(profile.c_str());
        if (l==IPC_GETVERSION) return 0x5666;
        return 0;
    }
    if (msg==WM_ML_IPC) {
        if (l==ML_IPC_NAVCTRL_INSERTITEM) return ++nextNavigationId;
        if (l==ML_IPC_NAVITEM_GETINFO) {
            auto& item=*reinterpret_cast<NAVITEM*>(w);
            item.id=reinterpret_cast<UINT_PTR>(item.hItem);
            return TRUE;
        }
        if (l==ML_IPC_TRACKSKINNEDPOPUPEX) {
            auto menu=reinterpret_cast<MLSKINNEDPOPUP*>(w)->hmenu;
            wchar_t text[128]{};
            for (int i=0;i<GetMenuItemCount(menu);++i)
                if (GetMenuStringW(menu,i,text,128,MF_BYPOSITION) && menuChoice==text) return GetMenuItemID(menu,i);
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
        BrowsePage page;
        page.tracks.push_back(song);
        store.rememberPage(song.server,{BrowseKind::tracks,{},{}},true,0,page);
    }
}
void checkJump(HWND player,HWND library,HINSTANCE module) {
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
    SetWindowTextW(edit,L"Test song");
    pumpUntil("Missing matches across the two servers",[&] {return matches(2);});
    wchar_t heading[128]{};
    LVCOLUMNW column{};column.mask=LVCF_TEXT;column.pszText=heading;column.cchTextMax=128;
    require(ListView_GetColumn(results(),0,&column) && std::wstring(heading)==L"2 matching tracks" &&
            resultTitle(0)==L"Test song 0" && resultTitle(1)==L"Test song 1" && nativeQueries==before,
            "The server query reached the playlist or returned incorrect tracks");
    choose(L"First server");
    pumpUntil("Server scope did not narrow results",[&] {return matches(1);});
    require(resultTitle(0)==L"Test song 0","Search returned a track from the other server");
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

void runOnDesktop(HDESK desktop,bool recovery) {
    require(SetThreadDesktop(desktop)!=FALSE,"Could not enter the private desktop");
    verifyDesktop(GetCurrentThreadId());
    BYTE keyboard[256]{};
    require(SetKeyboardState(keyboard)!=FALSE,"Could not initialize test thread key state");
    const auto directory=fs::path(profile)/L"Plugins"/L"Tangerine Stream";
    fs::create_directories(directory);
    if (recovery) makeFutureLibrary(directory/L"library.sqlite3",nullptr);
    else seedJump(directory);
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
        if (recovery) {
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
                    message.find(L"pending listens")!=message.npos && message.find(L"to submit them")!=message.npos &&
                    !fs::exists(directory/Store::separateLibraryDirectory),"Incorrect pending-listen recovery display");
            DestroyWindow(view);
            std::cout<<"PASS future library: plug-in displayed the pending-listen warning and kept the original profile"<<std::endl;
        } else checkJump(player,library,module);
    } catch (...) {plugin->quit();throw;}
    plugin->quit();
    FreeLibrary(dll);
    DestroyWindow(library);DestroyWindow(player);
}
}
void checkPlayerUI(bool recovery) {
    desktopName=L"TangerineTest-"+tangerine::wide(tangerine::randomHex());
    profile=(fs::temp_directory_path()/desktopName).wstring();
    HDESK desktop=CreateDesktopW(desktopName.c_str(),nullptr,nullptr,0,GENERIC_ALL,nullptr);
    require(desktop!=nullptr,"Could not create a private desktop for the UI test");
    std::exception_ptr error;
    std::thread worker([&] {
        try {runOnDesktop(desktop,recovery);} catch (...) {error=std::current_exception();}
    });
    worker.join();
    CloseDesktop(desktop);
    if (error) std::rethrow_exception(error);
}
}
