#include "library/user_access.hpp"
#include "resources/resources.h"
#include "storage/store.hpp"
#include "ui/dialog_form.hpp"
#include <algorithm>

namespace tangerine {

UserAccessWindow::~UserAccessWindow() {
    if (window_.frame) DestroyWindow(window_.frame);
}

void UserAccessWindow::open(HWND player, HWND owner, HINSTANCE module, const HostLibrary& library,
                           Store& store, HttpClient& http, const Server& server) {
    const bool changed = server.connectionRevision != server_.connectionRevision;
    if (changed && request_.valid()) throw Error("Wait for the previous server request to finish.");
    const bool reload = changed || !window_.form || !IsWindowVisible(window_.frame);
    library_ = &library;
    store_ = &store;
    http_ = &http;
    server_ = server;
    window_.show(player, owner, module, IDD_USER_ACCESS, dialog, reinterpret_cast<LPARAM>(this),
                 L"Users and Library Access \u2014 " + wide(server.name), 530, 473);
    if (changed) {
        ready_ = false;
        directory_ = {};
        SendDlgItemMessageW(window_.form,IDC_USER_PICK,CB_RESETCONTENT,0,0);
        select();
    }
    if (reload && !request_.valid()) run(Action::load);
    else if (request_.valid()) SetTimer(window_.form,1,111,nullptr);
}

void UserAccessWindow::showStatus(const std::wstring& text) {
    SetDlgItemTextW(window_.form, IDC_STATUS, text.c_str());
}

const ManagedUser* UserAccessWindow::selected() const {
    auto index = SendDlgItemMessageW(window_.form, IDC_USER_PICK, CB_GETCURSEL, 0, 0);
    return index > 0 && static_cast<size_t>(index) <= directory_.users.size() ? &directory_.users[index - 1] : nullptr;
}

void UserAccessWindow::select() {
    const auto user = selected();
    HWND form = window_.form, list = GetDlgItem(form, IDC_USER_LIBRARIES);
    confirming_ = false;
    SetDlgItemTextW(form, IDC_USERNAME, user ? wide(user->login).c_str() : L"");
    SetDlgItemTextW(form, IDC_NAME, user ? wide(user->name).c_str() : L"");
    SetDlgItemTextW(form, IDC_USER_EMAIL, user ? wide(user->email).c_str() : L"");
    SetDlgItemTextW(form, IDC_PASSWORD, L"");
    CheckDlgButton(form, IDC_USER_ADMIN, user && user->admin ? BST_CHECKED : BST_UNCHECKED);
    fillingLibraries_ = true;
    ListView_DeleteAllItems(list);
    int row = 0;
    for (const auto& [id,name] : directory_.libraries) {
        auto label = wide(name);
        LVITEMW item{};
        item.mask = LVIF_TEXT;
        item.iItem = row;
        item.pszText = label.data();
        ListView_InsertItem(list, &item);
        ListView_SetCheckState(list, row, user ? (user->admin || user->libraries.count(id)) : directory_.defaultLibraries.count(id));
        ++row;
    }
    fillingLibraries_ = false;
    if (!user) showStatus(L"New users receive the server's default libraries. Access can be changed after saving.");
    else showStatus(L"");
    buttons();
}

void UserAccessWindow::buttons() {
    HWND form = window_.form;
    const auto user = selected();
    const bool editing = ready_ && !request_.valid() && !confirming_;
    const bool self = user && user->id == directory_.signedIn;
    const bool admin = IsDlgButtonChecked(form,IDC_USER_ADMIN) != 0;
    ShowWindow(GetDlgItem(form,IDC_USER_LIBRARIES), admin ? SW_HIDE : SW_SHOWNA);
    SetDlgItemTextW(form,IDC_USER_LIB_LABEL, admin ? L"Library access: all libraries" : user ? L"&Library access" : L"Default library access");
    for (int id : {IDC_USER_PICK, IDC_NAME, IDC_USER_EMAIL}) EnableWindow(GetDlgItem(form,id),editing);
    for (int id : {IDC_USERNAME, IDC_PASSWORD, IDC_USER_ADMIN}) EnableWindow(GetDlgItem(form,id),editing && !self);
    const bool hasFields = !dialogText(form,IDC_USERNAME).empty() && !dialogText(form,IDC_NAME).empty() &&
                           (user || !dialogText(form,IDC_PASSWORD).empty());
    EnableWindow(GetDlgItem(form,IDC_USER_SAVE),editing && hasFields);
    EnableWindow(GetDlgItem(form,IDC_USER_REMOVE),ready_ && !request_.valid() && user && !self);
    SetDlgItemTextW(form,IDC_USER_REMOVE,confirming_ ? L"Confirm &delete" : L"&Delete user");
    SetDlgItemTextW(form,IDC_USER_REFRESH,confirming_ ? L"&Cancel" : L"&Refresh");
    EnableWindow(GetDlgItem(form,IDC_USER_REFRESH),!request_.valid());
}

void UserAccessWindow::run(Action action) {
    if (request_.valid()) return;
    const auto selectedUser = selected();
    auto original = selectedUser ? *selectedUser : ManagedUser{};
    auto edited = original;
    std::string password;
    std::set<int> grants;
    if (action == Action::save) {
        edited.login = utf8(dialogText(window_.form,IDC_USERNAME));
        edited.name = utf8(dialogText(window_.form,IDC_NAME));
        edited.email = utf8(dialogText(window_.form,IDC_USER_EMAIL));
        edited.admin = IsDlgButtonChecked(window_.form,IDC_USER_ADMIN) != 0;
        password = utf8(dialogText(window_.form,IDC_PASSWORD));
        int row = 0;
        const auto list = GetDlgItem(window_.form,IDC_USER_LIBRARIES);
        for (const auto& [id,name] : directory_.libraries) {
            if (ListView_GetCheckState(list,row)) grants.insert(id);
            ++row;
        }
        if (selectedUser && !edited.admin && grants.empty() && (original.admin || !original.libraries.empty()))
            throw Error("Select at least one library for a regular user.");
    }
    confirming_ = false;
    showStatus(action == Action::load ? L"Loading users and libraries..." : L"Saving changes...");
    request_ = std::async(std::launch::async, [store = store_, http = http_, profile = server_, action,
            original = std::move(original), edited = std::move(edited), grants = std::move(grants), password = std::move(password)] {
        if (!store->networkAvailable(profile.id)) throw Error("The server is offline.");
        auto account = store->server(profile.id);
        if (account.connectionRevision != profile.connectionRevision)
            throw Error("The server connection changed. Reopen Users and Library Access.");
        auto api = http->connect(account);
        Result result;
        result.selected = original.id;
        try {
            if (action == Action::remove) {
                api->removeUser(original);
                result.selected.clear();
                result.message = "User deleted.";
            } else if (action == Action::save) {
                const bool accountChanged = original.id.empty() || !password.empty() || original.login != edited.login ||
                    original.name != edited.name || original.email != edited.email || original.admin != edited.admin;
                if (accountChanged) result.selected = api->saveUser(edited,password);
                if (!original.id.empty() && !edited.admin && (original.admin || grants != original.libraries)) {
                    auto expected = original;
                    if (accountChanged) {
                        auto saved = api->userDirectory();
                        auto current = std::find_if(saved.users.begin(), saved.users.end(),
                            [&](const auto& user) {return user.id == original.id;});
                        if (current == saved.users.end() || (!original.admin && current->libraries != original.libraries))
                            throw Error("The account was saved, but library access changed elsewhere. Review it before saving again.");
                        expected = *current;
                    }
                    api->setUserLibraries(expected,grants);
                }
                result.message = "User saved.";
            }
        } catch (const std::exception& error) {
            // Reconcile after a failed write: never retry a create, delete, or password change automatically.
            result.message = error.what();
        }
        result.directory = api->userDirectory();
        return result;
    });
    buttons();
    SetTimer(window_.form,1,111,nullptr);
}

void UserAccessWindow::finish() {
    KillTimer(window_.form,1);
    ready_ = false;
    SetDlgItemTextW(window_.form, IDC_PASSWORD, L"");
    const auto combo = GetDlgItem(window_.form,IDC_USER_PICK);
    SendMessageW(combo,CB_RESETCONTENT,0,0);
    directory_ = {};
    select();
    auto result = request_.get();
    directory_ = std::move(result.directory);
    SendMessageW(combo,CB_ADDSTRING,0,reinterpret_cast<LPARAM>(L"New user..."));
    if (result.selected.empty()) result.selected = directory_.signedIn;
    int selection = 0, row = 0;
    for (const auto& user : directory_.users) {
        auto caption = wide(user.login);
        if (user.id == directory_.signedIn) caption += L" (signed in)";
        SendMessageW(combo,CB_ADDSTRING,0,reinterpret_cast<LPARAM>(caption.c_str()));
        ++row;
        if (user.id == result.selected) selection = row;
    }
    SendMessageW(combo,CB_SETCURSEL,selection,0);
    ready_ = true;
    select();
    if (!result.message.empty()) showStatus(wide(result.message));
}

void UserAccessWindow::layout() {
    const auto form = window_.form;
    RECT client{};
    GetClientRect(form,&client);
    auto px = [dpi=windowDpi(form)](int n){return MulDiv(n,dpi,96);};
    const int pad = px(9), gap = px(6), label = px(106), row = px(24);
    const int width = std::max(1L,client.right-2*pad);
    int y = pad;
    auto move = [&](int id,int x,int top,int w,int h) {MoveWindow(GetDlgItem(form,id),x,top,std::max(w,1),std::max(h,1),TRUE);};
    auto field = [&](int caption,int id) {
        move(caption,pad,y+px(4),label-gap,row);
        move(id,pad+label,y,width-label,id == IDC_USER_PICK ? px(250) : row);
        y += row+gap;
    };
    field(IDC_USER_PICK_LABEL,IDC_USER_PICK);
    field(IDC_USER_LOGIN_LABEL,IDC_USERNAME);
    field(IDC_USER_NAME_LABEL,IDC_NAME);
    field(IDC_USER_EMAIL_LABEL,IDC_USER_EMAIL);
    field(IDC_USER_PASS_LABEL,IDC_PASSWORD);
    move(IDC_USER_ADMIN,pad+label,y,width-label,row);
    y += row+gap;
    move(IDC_USER_LIB_LABEL,pad,y,width,row);
    y += px(19);
    const int bottom = client.bottom-pad-row, status = bottom-gap-px(37);
    move(IDC_USER_LIBRARIES,pad,y,width,status-y-gap);
    ListView_SetColumnWidth(GetDlgItem(form,IDC_USER_LIBRARIES),0,
                            std::max(1,width-systemMetricForDpi(SM_CXVSCROLL,windowDpi(form))-px(5)));
    move(IDC_STATUS,pad,status,width,px(37));
    const int button = std::min(px(106), std::max(1,(width-2*gap)/3));
    move(IDC_USER_REFRESH,pad,bottom,button,row);
    move(IDC_USER_REMOVE,pad+width-2*button-gap,bottom,button,row);
    move(IDC_USER_SAVE,pad+width-button,bottom,button,row);
}

INT_PTR CALLBACK UserAccessWindow::dialog(HWND form,UINT msg,WPARAM w,LPARAM l) {
    auto self = reinterpret_cast<UserAccessWindow*>(GetWindowLongPtrW(form,DWLP_USER));
    try {
        if (msg == WM_INITDIALOG) {
            self = reinterpret_cast<UserAccessWindow*>(l);
            self->window_.form = form;
            SetWindowLongPtrW(form,DWLP_USER,l);
            self->library_->skin(form,SKINNEDWND_TYPE_DIALOG,0);
            for (HWND child=GetWindow(form,GW_CHILD); child; child=GetWindow(child,GW_HWNDNEXT))
                self->library_->skin(child,SKINNEDWND_TYPE_AUTO,0);
            auto list = GetDlgItem(form,IDC_USER_LIBRARIES);
            ListView_SetExtendedListViewStyle(list,LVS_EX_CHECKBOXES|LVS_EX_FULLROWSELECT|LVS_EX_DOUBLEBUFFER);
            LVCOLUMNW column{};
            column.mask = LVCF_WIDTH;
            ListView_InsertColumn(list,0,&column);
            self->layout();
            self->buttons();
            return TRUE;
        }
        if (!self) return FALSE;
        if (msg == WM_SIZE || msg == 0x02e3 /* WM_DPICHANGED_AFTERPARENT */) self->layout();
        if (msg == WM_NCDESTROY) {self->window_.form=nullptr;self->window_.frame=nullptr;}
        if (msg == WM_CLOSE || (msg == WM_COMMAND && LOWORD(w) == IDCANCEL)) {
            SetDlgItemTextW(form,IDC_PASSWORD,L"");
            ShowWindow(self->window_.frame,SW_HIDE);
            return TRUE;
        }
        if (msg == WM_TIMER && self->request_.valid() &&
            self->request_.wait_for(std::chrono::seconds(0)) == std::future_status::ready) self->finish();
        if (msg == WM_NOTIFY && !self->fillingLibraries_) {
            auto* notify = reinterpret_cast<NMHDR*>(l);
            if (notify->idFrom == IDC_USER_LIBRARIES && notify->code == LVN_ITEMCHANGING) {
                auto* change = reinterpret_cast<NMLISTVIEW*>(notify);
                // Read-only lists stay skinned and scrollable, even during delete confirmation.
                if (((change->uNewState ^ change->uOldState) & LVIS_STATEIMAGEMASK) &&
                    (!self->ready_ || !self->selected() || self->request_.valid() || self->confirming_ || IsDlgButtonChecked(form,IDC_USER_ADMIN))) {
                    SetWindowLongPtrW(form,DWLP_MSGRESULT,TRUE);
                    return TRUE;
                }
            }
        }
        if (msg == WM_COMMAND && !self->request_.valid()) {
            const int id = LOWORD(w);
            if (id == IDC_USER_PICK && HIWORD(w) == CBN_SELCHANGE) self->select();
            if (HIWORD(w) == EN_CHANGE) self->buttons();
            if (HIWORD(w) != BN_CLICKED) return FALSE;
            if (id == IDC_USER_REFRESH) {
                if (self->confirming_) {self->confirming_=false;self->showStatus(L"");self->buttons();}
                else self->run(Action::load);
            }
            if (id == IDC_USER_ADMIN) {
                self->showStatus(!self->selected() && !IsDlgButtonChecked(form,id) ?
                    L"New users receive the server's default libraries. Access can be changed after saving." : L"");
                self->buttons();
            }
            if (self->ready_ && id == IDC_USER_SAVE) self->run(Action::save);
            if (self->ready_ && id == IDC_USER_REMOVE && self->selected() && self->selected()->id != self->directory_.signedIn) {
                if (self->confirming_) self->run(Action::remove);
                else {
                    self->confirming_ = true;
                    self->showStatus(L"Permanently delete " + wide(self->selected()->login) + L" from this server?");
                    self->buttons();
                    SetFocus(GetDlgItem(form,IDC_USER_REFRESH));
                }
            }
        }
    } catch (const std::exception& error) {
        if (self) {self->showStatus(wide(error.what()));self->buttons();}
    }
    return FALSE;
}
}
