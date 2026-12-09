#include "library/player_profiles.hpp"
#include "resources/resources.h"
#include "storage/store.hpp"
#include "ui/dialog_form.hpp"
#include <algorithm>
#include <charconv>

namespace tangerine {
namespace {
int readBitRate(HWND form) {
    auto text=utf8(dialogText(form,IDC_ADMIN_KBPS));
    if (text.empty()) return 0;
    int rate=0;
    const auto parsed=std::from_chars(text.data(),text.data()+text.size(),rate);
    if (parsed.ec!=std::errc{} || parsed.ptr!=text.data()+text.size() || rate<0)
        throw Error("Enter a whole number of kilobits per second.");
    return rate;
}
void addCombo(HWND combo,const std::wstring& text) {
    SendMessageW(combo,CB_ADDSTRING,0,reinterpret_cast<LPARAM>(text.c_str()));
}
}

PlayerProfilesWindow::~PlayerProfilesWindow() {
    if (window_.frame) DestroyWindow(window_.frame);
}
void PlayerProfilesWindow::open(PlayerAdminPage page, HWND player, HWND owner, HINSTANCE module,
                               const HostLibrary& library,Store& store,HttpClient& http,const Server& account) {
    if (pending_.valid() && server_.connectionRevision!=account.connectionRevision)
        throw Error("Wait for the previous server request to finish.");
    const bool changed=account.connectionRevision!=server_.connectionRevision;
    page_=page;
    server_=account;
    library_=&library;
    store_=&store;
    http_=&http;
    auto title=std::wstring(players()?L"Registered Players":L"Transcoding Profiles")+L" \u2014 "+wide(account.name);
    window_.show(player,owner,module,IDD_PLAYER_PROFILES,dialog,reinterpret_cast<LPARAM>(this),title,555,345);
    if (changed) {
        ready_=false;
        directory_={};
        SendDlgItemMessageW(window_.form,IDC_ADMIN_PICK,CB_RESETCONTENT,0,0);
        select();
    }
    if (!pending_.valid()) fetch(selectedId());
    else SetTimer(window_.form,1,111,nullptr);
}
void PlayerProfilesWindow::status(const std::wstring& text) {SetDlgItemTextW(window_.form,IDC_STATUS,text.c_str());}
int PlayerProfilesWindow::selection() const {
    int row=static_cast<int>(SendDlgItemMessageW(window_.form,IDC_ADMIN_PICK,CB_GETCURSEL,0,0));
    if (offersNew()) --row;
    const auto size=players()?directory_.players.size():directory_.profiles.size();
    return row>=0 && static_cast<size_t>(row)<size ? row : -1;
}
std::string PlayerProfilesWindow::selectedId() const {
    int row=selection();
    if (row<0) return {};
    return players()?directory_.players[row].id:directory_.profiles[row].id;
}
void PlayerProfilesWindow::fetch(std::string id,Write write) {
    if (pending_.valid()) return;
    confirming_=false;
    status(write?L"Saving changes...":L"Loading...");
    pending_=std::async(std::launch::async,[page=page_,http=http_,store=store_,server=server_,id=std::move(id),write=std::move(write)] {
        auto account=store->server(server.id);
        if (account.connectionRevision!=server.connectionRevision || !store->networkAvailable(account.id))
            throw Error("The server connection changed. Reopen Server Administration.");
        auto api=http->connect(account);
        Result result;
        result.id=id;
        if (write) {
            try {result.id=write(*api);result.status="Changes saved.";}
            catch (const std::exception& error) {result.status=error.what();}
        }
        result.directory=api->playerDirectory(page);
        return result;
    });
    controls();
    SetTimer(window_.form,1,111,nullptr);
}
void PlayerProfilesWindow::finish() {
    KillTimer(window_.form,1);
    HWND list=GetDlgItem(window_.form,IDC_ADMIN_PICK);
    SendMessageW(list,CB_RESETCONTENT,0,0);
    directory_={};
    ready_=false;
    select();
    auto result=pending_.get();
    directory_=std::move(result.directory);
    int index=0, choice=-1;
    if (offersNew()) {addCombo(list,L"New profile...");++index;}
    for (const auto& player:directory_.players) {
        auto label=wide(player.name.empty()?player.client:player.name);
        if (!player.ownerName.empty()) label+=L" \u2014 "+wide(player.ownerName);
        addCombo(list,label);
        if (player.id==result.id || choice<0) choice=index;
        ++index;
    }
    if (!players()) for (const auto& profile:directory_.profiles) {
        addCombo(list,wide(profile.name));
        if (profile.id==result.id || choice<0) choice=index;
        ++index;
    }
    SendMessageW(list,CB_SETCURSEL,choice>=0?choice:0,0);
    ready_=true;
    select();
    if (!result.status.empty()) status(wide(result.status));
}
void PlayerProfilesWindow::select() {
    HWND form=window_.form;
    const int row=selection();
    confirming_=false;
    RegisteredPlayer player;
    TranscodingProfile profile;
    if (row>=0) {
        if (players()) player=directory_.players[row];
        else profile=directory_.profiles[row];
    }
    SetDlgItemTextW(form,IDC_NAME,wide(players()?player.name:profile.name).c_str());
    SetDlgItemTextW(form,IDC_ADMIN_FORMAT,wide(profile.format).c_str());
    SetDlgItemTextW(form,IDC_ADMIN_COMMAND,wide(profile.command).c_str());
    int kbps=players()?player.maxKbps:profile.defaultKbps;
    SetDlgItemTextW(form,IDC_ADMIN_KBPS,kbps?std::to_wstring(kbps).c_str():L"");
    if (players()) {
        auto combo=GetDlgItem(form,IDC_ADMIN_PROFILE);
        SendMessageW(combo,CB_RESETCONTENT,0,0);
        addCombo(combo,L"No profile");
        int selected=0, index=0;
        for (const auto& item:directory_.profiles) {
            addCombo(combo,wide(item.name));
            ++index;
            if (item.id==player.profileId) selected=index;
        }
        // Do not erase an unlisted profile on an unrelated player edit.
        if (!player.profileId.empty() && selected==0) {addCombo(combo,L"Unavailable profile");selected=index+1;}
        SendMessageW(combo,CB_SETCURSEL,selected,0);
        CheckDlgButton(form,IDC_ADMIN_PATH,player.realPaths?BST_CHECKED:BST_UNCHECKED);
        CheckDlgButton(form,IDC_ADMIN_LISTENS,player.submitListens?BST_CHECKED:BST_UNCHECKED);
        status(row<0?L"No registered players.":L"Client: "+wide(player.client));
    } else status(directory_.editProfiles ? L"" : L"Transcoding profiles are read-only for this account or server.");
    controls();
}
void PlayerProfilesWindow::controls() {
    auto form=window_.form;
    const bool idle=ready_ && !pending_.valid();
    const bool editable=idle && !confirming_ && (players()?selection()>=0:directory_.editProfiles);
    EnableWindow(GetDlgItem(form,IDC_ADMIN_PICK),idle && !confirming_);
    for (auto id:{IDC_NAME,IDC_ADMIN_KBPS,IDC_ADMIN_FORMAT,IDC_ADMIN_COMMAND})
        SendDlgItemMessageW(form,id,EM_SETREADONLY,!editable,0);
    for (auto id:{IDC_ADMIN_PROFILE,IDC_ADMIN_PATH,IDC_ADMIN_LISTENS,IDC_ADMIN_SAVE}) EnableWindow(GetDlgItem(form,id),editable);
    EnableWindow(GetDlgItem(form,IDC_ADMIN_REMOVE),idle && selection()>=0 && (players()||directory_.editProfiles));
    EnableWindow(GetDlgItem(form,IDC_ADMIN_REFRESH),!pending_.valid());
    SetDlgItemTextW(form,IDC_ADMIN_REFRESH,confirming_?L"&Cancel":L"&Refresh");
    SetDlgItemTextW(form,IDC_ADMIN_REMOVE,confirming_?L"Confirm &delete":L"&Delete");
}
void PlayerProfilesWindow::save() {
    int row=selection();
    HWND form=window_.form;
    auto name=utf8(dialogText(form,IDC_NAME));
    if (name.empty()) throw Error("Enter a name.");
    int kbps=readBitRate(form);
    if (players()) {
        if (row<0) return;
        auto original=directory_.players[row], edited=original;
        edited.name=std::move(name);
        edited.maxKbps=kbps;
        edited.realPaths=IsDlgButtonChecked(form,IDC_ADMIN_PATH)!=0;
        edited.submitListens=IsDlgButtonChecked(form,IDC_ADMIN_LISTENS)!=0;
        int profile=static_cast<int>(SendDlgItemMessageW(form,IDC_ADMIN_PROFILE,CB_GETCURSEL,0,0));
        if (profile==0) edited.profileId.clear();
        else if (profile>0 && static_cast<size_t>(profile)<=directory_.profiles.size()) edited.profileId=directory_.profiles[profile-1].id;
        fetch(original.id,[original,edited](ServerApi& api){api.savePlayer(original,edited);return original.id;});
    } else {
        if (!directory_.editProfiles) return;
        auto original=row<0?TranscodingProfile{}:directory_.profiles[row];
        TranscodingProfile edited{original.id,std::move(name),utf8(dialogText(form,IDC_ADMIN_FORMAT)),
                                  utf8(dialogText(form,IDC_ADMIN_COMMAND)),kbps};
        if (edited.format.empty() || edited.command.empty()) throw Error("Enter a target format and encoder command.");
        fetch(original.id,[original,edited](ServerApi& api){return api.saveTranscoding(original,edited);});
    }
}
void PlayerProfilesWindow::remove() {
    const int row=selection();
    if (row<0 || (!players() && !directory_.editProfiles)) return;
    if (!confirming_) {
        confirming_=true;
        auto prompt=L"Delete "+wide(players()?directory_.players[row].name:directory_.profiles[row].name)+L"?";
        if (players() && directory_.players[row].hasApiKey) prompt+=L" Its API key will stop working.";
        status(prompt);
        controls();
        SetFocus(GetDlgItem(window_.form,IDC_ADMIN_REFRESH));
    } else if (players()) {
        auto item=directory_.players[row];
        fetch(item.id,[item](ServerApi& api){api.removePlayer(item);return std::string{};});
    } else {
        auto item=directory_.profiles[row];
        fetch(item.id,[item](ServerApi& api){api.removeTranscoding(item);return std::string{};});
    }
}
void PlayerProfilesWindow::layout() {
    auto form=window_.form;
    RECT r{};GetClientRect(form,&r);
    auto px=[dpi=windowDpi(form)](int n){return MulDiv(n,dpi,96);};
    int pad=px(8), gap=px(7), row=px(25), label=px(122), width=std::max(1L,r.right-2*pad), y=pad;
    auto move=[&](int id,int x,int top,int w,int h){MoveWindow(GetDlgItem(form,id),x,top,std::max(1,w),std::max(1,h),TRUE);};
    auto field=[&](int caption,int id,int h){
        move(caption,pad,y+px(4),label-gap,row);move(id,pad+label,y,width-label,h);y+=row+gap;
    };
    field(IDC_ADMIN_PICK_LABEL,IDC_ADMIN_PICK,px(240));
    field(IDC_ADMIN_NAME_LABEL,IDC_NAME,row);
    field(IDC_ADMIN_FORMAT_LABEL,players()?IDC_ADMIN_PROFILE:IDC_ADMIN_FORMAT,players()?px(200):row);
    field(IDC_ADMIN_KBPS_LABEL,IDC_ADMIN_KBPS,row);
    int bottom=r.bottom-pad-row,statusY=bottom-gap-px(40);
    if (players()) {
        move(IDC_ADMIN_PATH,pad+label,y,width-label,row);
        move(IDC_ADMIN_LISTENS,pad+label,y+row+gap,width-label,row);
    } else {
        move(IDC_ADMIN_CMD_LABEL,pad,y+px(4),label-gap,row);
        move(IDC_ADMIN_COMMAND,pad+label,y,width-label,std::max(row,statusY-y-gap));
    }
    move(IDC_STATUS,pad,statusY,width,px(40));
    int button=std::min(px(112),std::max(1,(width-2*gap)/3));
    move(IDC_ADMIN_REFRESH,pad,bottom,button,row);
    move(IDC_ADMIN_REMOVE,pad+width-2*button-gap,bottom,button,row);
    move(IDC_ADMIN_SAVE,pad+width-button,bottom,button,row);
}
INT_PTR CALLBACK PlayerProfilesWindow::dialog(HWND form,UINT msg,WPARAM w,LPARAM l) {
    auto self=reinterpret_cast<PlayerProfilesWindow*>(GetWindowLongPtrW(form,DWLP_USER));
    try {
        if (msg==WM_INITDIALOG) {
            self=reinterpret_cast<PlayerProfilesWindow*>(l);
            self->window_.form=form;
            SetWindowLongPtrW(form,DWLP_USER,l);
            self->library_->skin(form,SKINNEDWND_TYPE_DIALOG,0);
            for (auto child=GetWindow(form,GW_CHILD);child;child=GetWindow(child,GW_HWNDNEXT)) self->library_->skin(child,SKINNEDWND_TYPE_AUTO,0);
            bool players=self->players();
            for (auto id:{IDC_ADMIN_PROFILE,IDC_ADMIN_PATH,IDC_ADMIN_LISTENS}) ShowWindow(GetDlgItem(form,id),players?SW_SHOWNA:SW_HIDE);
            for (auto id:{IDC_ADMIN_FORMAT,IDC_ADMIN_CMD_LABEL,IDC_ADMIN_COMMAND}) ShowWindow(GetDlgItem(form,id),players?SW_HIDE:SW_SHOWNA);
            SetDlgItemTextW(form,IDC_ADMIN_PICK_LABEL,players?L"Registered &player":L"Transcoding &profile");
            SetDlgItemTextW(form,IDC_ADMIN_FORMAT_LABEL,players?L"Transcoding &profile":L"Target &format");
            SetDlgItemTextW(form,IDC_ADMIN_KBPS_LABEL,players?L"Max. kbps":L"Default kbps");
            self->layout();self->controls();
            return TRUE;
        }
        if (!self) return FALSE;
        if (msg==WM_SIZE || msg==0x02e3) self->layout();
        if (msg==WM_NCDESTROY) {self->window_.form=nullptr;self->window_.frame=nullptr;}
        if (msg==WM_CLOSE || (msg==WM_COMMAND && LOWORD(w)==IDCANCEL)) {ShowWindow(self->window_.frame,SW_HIDE);return TRUE;}
        if (msg==WM_TIMER && self->pending_.valid() && self->pending_.wait_for(std::chrono::seconds(0))==std::future_status::ready) self->finish();
        if (msg==WM_COMMAND && !self->pending_.valid()) {
            int id=LOWORD(w);
            if (id==IDC_ADMIN_PICK && HIWORD(w)==CBN_SELCHANGE) self->select();
            if (HIWORD(w)!=BN_CLICKED) return FALSE;
            if (id==IDC_ADMIN_REFRESH) {
                if (self->confirming_) self->select();
                else self->fetch(self->selectedId());
            }
            if (self->ready_ && id==IDC_ADMIN_SAVE && !self->confirming_) self->save();
            if (self->ready_ && id==IDC_ADMIN_REMOVE) self->remove();
        }
    } catch (const std::exception& error) {if (self) {self->status(wide(error.what()));self->controls();}}
    return FALSE;
}
}
