#include "library/ordinary_playlist.hpp"
#include "catalog/collection.hpp"
#include "catalog/sync.hpp"
#include "resources/resources.h"
#include "storage/store.hpp"
#include "ui/dialog_form.hpp"
#include <algorithm>
#include <commdlg.h>
#include <fstream>

namespace tangerine {
namespace {
std::filesystem::path choosePlaylistFile(HWND form, bool artwork) {
    wchar_t filename[32768]{};
    OPENFILENAMEW picker{};
    picker.lStructSize = sizeof(picker);
    picker.hwndOwner = form;
    picker.lpstrTitle = artwork ? L"Upload playlist artwork" : L"Import server playlist";
    picker.lpstrFilter = artwork ? L"Artwork (*.jpg; *.jpeg; *.png; *.gif; *.webp)\0*.jpg;*.jpeg;*.png;*.gif;*.webp\0" :
        L"Playlists (*.m3u; *.m3u8)\0*.m3u;*.m3u8\0";
    picker.lpstrFile = filename;
    picker.nMaxFile = std::size(filename);
    picker.Flags = OFN_EXPLORER | OFN_PATHMUSTEXIST | OFN_FILEMUSTEXIST | OFN_NOCHANGEDIR;
    if (GetOpenFileNameW(&picker)) return filename;
    if (CommDlgExtendedError()) throw Error("Windows could not open the file picker.");
    return {};
}

std::string readPlaylistFile(const std::filesystem::path& file, bool artwork) {
    std::ifstream input(file, std::ios::binary | std::ios::ate);
    const auto size = input.tellg();
    if (size <= 0 || size > 64 * MiB) throw Error("Choose a nonempty file of up to 64 MiB.");
    std::string bytes(static_cast<size_t>(size), '\0');
    input.seekg(0);
    if (!input.read(bytes.data(), size)) throw Error("Could not read the selected file.");
    if (!artwork && !MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, bytes.data(), int(bytes.size()), nullptr, 0)) {
        if (_wcsicmp(file.extension().c_str(), L".m3u8") == 0) throw Error("The M3U8 file is not valid UTF-8.");
        int length = MultiByteToWideChar(CP_ACP, 0, bytes.data(), int(bytes.size()), nullptr, 0);
        std::wstring local(length, L'\0');
        if (!MultiByteToWideChar(CP_ACP, 0, bytes.data(), int(bytes.size()), local.data(), length))
            throw Error("Could not read the M3U text encoding.");
        return utf8(local);
    }
    return bytes;
}
}

OrdinaryPlaylistWindow::~OrdinaryPlaylistWindow() {
    if (window_.frame) DestroyWindow(window_.frame);
}

void OrdinaryPlaylistWindow::open(HWND player, HWND owner, HINSTANCE module, const HostLibrary& host, Store& store,
                                  HttpClient& http, CatalogSync& catalog, std::vector<Server> servers, const std::string& id) {
    if (servers.empty()) throw Error("Select a Navidrome server.");
    // A skin reload may have destroyed the form and its completion timer.
    if (!window_.form && job_.valid() && job_.wait_for(std::chrono::seconds(0)) == std::future_status::ready)
        job_.get();
    if (job_.valid()) throw Error("Wait for the playlist request to finish.");
    host_ = &host;
    store_ = &store;
    http_ = &http;
    catalog_ = &catalog;
    servers_ = std::move(servers);
    playlist_ = {id, {}, {}, {}};
    loaded_ = confirming_ = createUnconfirmed_ = false;
    selectRow_ = -1;
    window_.show(player, owner, module, IDD_ORDINARY_PLAYLIST, dialog, reinterpret_cast<LPARAM>(this),
                 L"Server Playlist", 593, 407);
    auto form = window_.form;
    auto combo = GetDlgItem(form, IDC_SERVERS);
    SendMessageW(combo, CB_RESETCONTENT, 0, 0);
    for (const auto& s : servers_)
        SendMessageW(combo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(wide(s.name).c_str()));
    SendMessageW(combo, CB_SETCURSEL, 0, 0);
    ListView_SetItemCount(GetDlgItem(form, IDC_RESULTS), 0);
    SetDlgItemTextW(form, IDC_NAME, L"");
    SetDlgItemTextW(form, IDC_STATUS, L"");
    if (!id.empty()) request();
    else { controls(); SetFocus(GetDlgItem(form, IDC_NAME)); }
}

void OrdinaryPlaylistWindow::request(Mutation mutate, AfterWrite after) {
    if (job_.valid()) return;
    const auto serverIndex = SendDlgItemMessageW(window_.form, IDC_SERVERS, CB_GETCURSEL, 0, 0);
    if (serverIndex < 0 || static_cast<size_t>(serverIndex) >= servers_.size()) throw Error("Select a server.");
    confirming_ = false;
    SetDlgItemTextW(window_.form, IDC_STATUS, mutate ? L"Saving playlist..." : L"Loading playlist...");
    job_ = std::async(std::launch::async, [id = playlist_.id, server = servers_[serverIndex], store = store_,
        http = http_, catalog = catalog_, mutate = std::move(mutate), after] {
        Result result;
        result.playlist.id = id;
        try {
            auto account = store->server(server.id);
            if (!store->networkAvailable(server.id) || server.connectionRevision != account.connectionRevision)
                throw Error("The server connection changed. Reopen the playlist editor.");
            auto api = http->connect(account);
            if (mutate) {
                try {
                    auto saved = mutate(*api);
                    if (after == AfterWrite::imported) {
                        // The native import returns M3U, not an ID. Do not guess by title.
                        result.imported = wide(saved);
                        catalog->request(account.id, {BrowseKind::playlists, {}, {}}, true);
                        return result;
                    }
                    result.playlist.id = std::move(saved);
                }
                catch (...) {
                    // Never replay a write whose reply was lost.
                    if (id.empty()) catalog->request(account.id, {BrowseKind::playlists, {}, {}}, true);
                    else catalog->playlistSaved(account.id, id);
                    throw;
                }
                catalog->playlistSaved(account.id, result.playlist.id);
            }
            result.deleted = after == AfterWrite::close;
            if (!result.deleted) result.playlist = api->ordinaryPlaylist(result.playlist.id);
        } catch (const std::exception& e) { result.error = wide(e.what()); }
        return result;
    });
    controls();
    SetTimer(window_.form, 1, 111, nullptr);
}

void OrdinaryPlaylistWindow::finish() {
    if (!job_.valid() || job_.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
    auto form = window_.form;
    KillTimer(form, 1);
    auto result = job_.get();
    if (result.deleted) { ShowWindow(window_.frame, SW_HIDE); return; }
    if (!result.imported.empty()) {
        SetDlgItemTextW(form, IDC_STATUS, result.imported.c_str());
        controls();
        return;
    }
    playlist_ = std::move(result.playlist);
    loaded_ = result.error.empty();
    createUnconfirmed_ = !loaded_ && playlist_.id.empty();
    auto list = GetDlgItem(form, IDC_RESULTS);
    ListView_SetItemCount(list, static_cast<int>(playlist_.entries.size()));
    if (!playlist_.entries.empty() && selectRow_ >= 0) {
        selectRow_ = std::min(selectRow_, static_cast<int>(playlist_.entries.size()) - 1);
        ListView_SetItemState(list, selectRow_, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
        ListView_EnsureVisible(list, selectRow_, FALSE);
    }
    InvalidateRect(list, nullptr, TRUE);
    if (loaded_) SetDlgItemTextW(form, IDC_NAME, wide(playlist_.name).c_str());
    auto status = loaded_ ? std::to_wstring(playlist_.entries.size()) +
        (playlist_.entries.size() == 1 ? L" track" : L" tracks") + L"  \u00b7  Drop tracks or albums here." : result.error;
    if (createUnconfirmed_) status += L" Check Playlists before creating another.";
    SetDlgItemTextW(form, IDC_STATUS, status.c_str());
    controls();
}

void OrdinaryPlaylistWindow::controls() {
    auto form = window_.form;
    const bool available = !job_.valid();
    const bool editing = available && loaded_ && !confirming_;
    const auto row = ListView_GetNextItem(GetDlgItem(form, IDC_RESULTS), -1, LVNI_SELECTED);
    const auto name = dialogText(form, IDC_NAME);
    SetDlgItemTextW(form, IDC_PLAYLIST_NAME_SAVE, playlist_.id.empty() ? L"&Create" : L"&Rename");
    SetDlgItemTextW(form, IDC_PLAYLIST_DELETE, confirming_ ? L"Confirm &delete" : L"&Delete playlist");
    SetDlgItemTextW(form, IDC_PLAYLIST_RELOAD, confirming_ ? L"&Cancel" : L"Re&fresh");
    EnableWindow(GetDlgItem(form, IDC_SERVERS), available && playlist_.id.empty() && servers_.size() > 1);
    EnableWindow(GetDlgItem(form, IDC_NAME), available && !confirming_ && !createUnconfirmed_);
    EnableWindow(GetDlgItem(form, IDC_PLAYLIST_NAME_SAVE), available && !confirming_ && !createUnconfirmed_ &&
        (playlist_.id.empty() || loaded_) && name.find_first_not_of(L" \t\r\n") != name.npos && wide(playlist_.name) != name);
    EnableWindow(GetDlgItem(form, IDC_PLAYLIST_DELETE), available && loaded_);
    ShowWindow(GetDlgItem(form, IDC_PLAYLIST_IMPORT), playlist_.id.empty() ? SW_SHOWNA : SW_HIDE);
    ShowWindow(GetDlgItem(form, IDC_PLAYLIST_ART), playlist_.id.empty() ? SW_HIDE : SW_SHOWNA);
    ShowWindow(GetDlgItem(form, IDC_PLAYLIST_ART_REMOVE), playlist_.id.empty() ? SW_HIDE : SW_SHOWNA);
    EnableWindow(GetDlgItem(form, IDC_PLAYLIST_IMPORT), available && playlist_.id.empty() && !createUnconfirmed_);
    EnableWindow(GetDlgItem(form, IDC_PLAYLIST_ART), editing);
    EnableWindow(GetDlgItem(form, IDC_PLAYLIST_ART_REMOVE), editing && !playlist_.uploadedImage.empty());
    EnableWindow(GetDlgItem(form, IDC_PLAYLIST_RELOAD), available && !playlist_.id.empty());
    EnableWindow(GetDlgItem(form, IDC_PLAYLIST_UP), editing && row > 0);
    EnableWindow(GetDlgItem(form, IDC_PLAYLIST_DOWN), editing && row >= 0 && size_t(row + 1) < playlist_.entries.size());
    EnableWindow(GetDlgItem(form, IDC_PLAYLIST_REMOVE), editing && row >= 0);
}

void OrdinaryPlaylistWindow::command(int id) {
    if (job_.valid() || !IsWindowEnabled(GetDlgItem(window_.form, id))) return;
    if (id == IDC_PLAYLIST_RELOAD) { request(); return; }
    if (id == IDC_PLAYLIST_IMPORT) {
        auto file = choosePlaylistFile(window_.form, false);
        if (!file.empty()) request([file](ServerApi& api) {
            return api.importPlaylist(readPlaylistFile(file, false), utf8(file.stem().wstring()));
        }, AfterWrite::imported);
        return;
    }
    if (id == IDC_PLAYLIST_ART || id == IDC_PLAYLIST_ART_REMOVE) {
        std::filesystem::path file;
        const auto playlist = playlist_.id;
        auto index = SendDlgItemMessageW(window_.form, IDC_SERVERS, CB_GETCURSEL, 0, 0);
        if (index < 0 || size_t(index) >= servers_.size()) return;
        const auto server = servers_[index].id;
        if (id == IDC_PLAYLIST_ART) {
            file = choosePlaylistFile(window_.form, true);
            if (file.empty() || playlist_.id != playlist || job_.valid()) return;
        }
        request([playlist, previous = playlist_.uploadedImage, store = store_, server, file](ServerApi& api) {
            std::optional<std::string> image;
            if (!file.empty()) image = readPlaylistFile(file, true);
            api.setPlaylistImage(playlist, previous, image);
            store->discardArtwork(server, {{BrowseKind::playlistTracks,playlist,{},server}, {}, "pl-" + playlist});
            return playlist;
        });
        return;
    }
    auto row = ListView_GetNextItem(GetDlgItem(window_.form, IDC_RESULTS), -1, LVNI_SELECTED);
    selectRow_ = row;
    PlaylistChange change{PlaylistEdit::rename, playlist_.id, playlist_.revision, {}};
    switch (id) {
    case IDC_PLAYLIST_NAME_SAVE:
        change.action = playlist_.id.empty() ? PlaylistEdit::create : PlaylistEdit::rename;
        change.name = utf8(dialogText(window_.form, IDC_NAME));
        break;
    case IDC_PLAYLIST_DELETE:
        if (!confirming_) {
            confirming_ = true;
            SetDlgItemTextW(window_.form, IDC_STATUS, L"Permanently delete this playlist from the server?");
            controls();
            SetFocus(GetDlgItem(window_.form, IDC_PLAYLIST_RELOAD));
            return;
        }
        change.action = PlaylistEdit::erase;
        break;
    case IDC_PLAYLIST_REMOVE: case IDC_PLAYLIST_UP: case IDC_PLAYLIST_DOWN: {
        if (row < 0 || size_t(row) >= playlist_.entries.size()) return;
        const auto& entry = playlist_.entries[row];
        change.action = PlaylistEdit::remove;
        change.position = entry.position;
        change.song = entry.song;
        if (id != IDC_PLAYLIST_REMOVE) {
            selectRow_ = row + (id == IDC_PLAYLIST_UP ? -1 : 1);
            const auto& neighbor = playlist_.entries.at(selectRow_);
            change.action = PlaylistEdit::move;
            change.destination = neighbor.position;
            change.neighbor = neighbor.song;
        }
        break;
    }
    default: return;
    }
    request([change](ServerApi& api) { return api.editOrdinaryPlaylist(change); },
            change.action == PlaylistEdit::erase ? AfterWrite::close : AfterWrite::reload);
}

bool OrdinaryPlaylistWindow::drop(POINT screen, bool released, const std::vector<BrowseLocation>& albums,
                                  const std::vector<Track>& tracks) {
    HWND hit = WindowFromPoint(screen);
    if (!window_.form || !IsWindowVisible(window_.form) || (hit != window_.form && !IsChild(window_.form, hit))) return false;
    auto index = SendDlgItemMessageW(window_.form, IDC_SERVERS, CB_GETCURSEL, 0, 0);
    const bool ready = loaded_ && !job_.valid() && !confirming_ && index >= 0 && size_t(index) < servers_.size();
    bool allowed = ready && std::all_of(albums.begin(), albums.end(), [&](const auto& album) {
        return album.kind == BrowseKind::albumTracks && album.server == servers_[index].id;
    }) && std::all_of(tracks.begin(), tracks.end(), [&](const auto& track) { return track.server == servers_[index].id; });
    SetCursor(LoadCursorW(nullptr, allowed ? IDC_ARROW : IDC_NO));
    if (allowed && released) {
        std::vector<std::string> songs;
        for (const auto& track : tracks) songs.push_back(track.id);
        request([playlist = playlist_.id, store = store_, http = http_, albums, songs = std::move(songs)](ServerApi& api) mutable {
            for (const auto& album : albums) {
                for (const auto& track : resolveCollectionTracks(*store, *http, album, OfflineTracks::all))
                    songs.push_back(track.id);
            }
            if (songs.empty()) throw Error("No tracks to add.");
            if (api.appendPlaylistTracks(playlist, songs) != songs.size()) throw Error("Only some tracks were added. Refresh to see which ones.");
            return playlist;
        });
    }
    return true;
}

void OrdinaryPlaylistWindow::layout() {
    HWND form = window_.form;
    RECT area{};
    GetClientRect(form, &area);
    const auto dpi = windowDpi(form);
    auto px = [dpi](int n) { return MulDiv(n, dpi, 96); };
    const int pad = px(7), width = std::max(1, int(area.right) - 2 * pad), height = px(26), label = px(49);
    const int button = std::max(1, std::min(px(103), (width - 4 * pad) / 5));
    auto move = [form](int id, int x, int y, int w, int h) { MoveWindow(GetDlgItem(form,id),x,y,std::max(1,w),std::max(1,h),TRUE); };
    move(IDC_PLAYLIST_SERVER_LABEL,pad,pad+px(2),label,height);
    move(IDC_SERVERS,pad+label,pad,width-label,px(148));
    const int nameY = height + 2*pad;
    move(IDC_PLAYLIST_NAME_LABEL,pad,nameY+px(2),label,height);
    move(IDC_NAME,pad+label,nameY,width-label-button-pad,height);
    move(IDC_PLAYLIST_NAME_SAVE,pad+width-button,nameY,button,height);
    const int bottom = area.bottom-pad-height;
    const int files = nameY + height + pad, fileButton = std::min(px(136), (width-pad)/2);
    move(IDC_PLAYLIST_IMPORT,pad,files,fileButton,height);
    move(IDC_PLAYLIST_ART,pad,files,fileButton,height);
    move(IDC_PLAYLIST_ART_REMOVE,2*pad+fileButton,files,fileButton,height);
    const int status = bottom-px(38), top = files+height+pad;
    move(IDC_RESULTS,pad,top,width,status-top-pad);
    auto list = GetDlgItem(form, IDC_RESULTS);
    auto columns = std::max(1, width-systemMetricForDpi(SM_CXVSCROLL,dpi)-px(6));
    int number = std::min(px(46), columns/5);
    ListView_SetColumnWidth(list,0,number);
    ListView_SetColumnWidth(list,1,(columns-number)*3/5);
    ListView_SetColumnWidth(list,2,columns-number-(columns-number)*3/5);
    move(IDC_STATUS,pad,status,width,px(37));
    move(IDC_PLAYLIST_RELOAD,pad,bottom,button,height);
    move(IDC_PLAYLIST_UP,pad+button+pad,bottom,button,height);
    move(IDC_PLAYLIST_DOWN,pad+2*(button+pad),bottom,button,height);
    move(IDC_PLAYLIST_REMOVE,pad+3*(button+pad),bottom,button,height);
    move(IDC_PLAYLIST_DELETE,pad+width-button,bottom,button,height);
}

INT_PTR CALLBACK OrdinaryPlaylistWindow::dialog(HWND form, UINT msg, WPARAM w, LPARAM l) {
    auto self = reinterpret_cast<OrdinaryPlaylistWindow*>(GetWindowLongPtrW(form, DWLP_USER));
    try {
        if (msg == WM_INITDIALOG) {
            self = reinterpret_cast<OrdinaryPlaylistWindow*>(l);
            self->window_.form = form;
            SetWindowLongPtrW(form, DWLP_USER, l);
            self->host_->skin(form, SKINNEDWND_TYPE_DIALOG, 0);
            for (auto child = GetWindow(form,GW_CHILD); child; child = GetWindow(child,GW_HWNDNEXT))
                self->host_->skin(child, SKINNEDWND_TYPE_AUTO, 0);
            HWND list = GetDlgItem(form, IDC_RESULTS);
            ListView_SetExtendedListViewStyle(list,LVS_EX_FULLROWSELECT | LVS_EX_LABELTIP | LVS_EX_DOUBLEBUFFER);
            int col = 0;
            for (auto title : {L"#", L"Title", L"Artist"}) {
                LVCOLUMNW column{};
                column.mask = LVCF_TEXT;
                column.pszText = const_cast<wchar_t*>(title);
                ListView_InsertColumn(list, col, &column);
                ++col;
            }
            self->layout();
            return TRUE;
        }
        if (!self) return FALSE;
        if (msg == WM_SIZE || msg == 0x02e3 /* WM_DPICHANGED_AFTERPARENT */) self->layout();
        if (msg == WM_TIMER) self->finish();
        if (msg == WM_NCDESTROY) { self->window_.form = nullptr; self->window_.frame = nullptr; }
        if (msg == WM_CLOSE || (msg == WM_COMMAND && LOWORD(w) == IDCANCEL)) {
            ShowWindow(self->window_.frame, SW_HIDE);
            return TRUE;
        }
        if (msg == WM_NOTIFY && reinterpret_cast<NMHDR*>(l)->code == LVN_ITEMCHANGED) self->controls();
        if (msg == WM_NOTIFY && reinterpret_cast<NMHDR*>(l)->code == LVN_GETDISPINFOW) {
            auto& item = reinterpret_cast<NMLVDISPINFOW*>(l)->item;
            if ((item.mask & LVIF_TEXT) && item.pszText && item.cchTextMax > 0 &&
                item.iItem >= 0 && size_t(item.iItem) < self->playlist_.entries.size()) {
                const auto& track = self->playlist_.entries[item.iItem];
                auto text = item.iSubItem == 0 ? std::to_wstring(track.position) : wide(item.iSubItem == 1 ? track.title : track.artist);
                lstrcpynW(item.pszText, text.c_str(), item.cchTextMax);
            }
            return TRUE;
        }
        if (msg == WM_COMMAND && LOWORD(w) == IDC_NAME && HIWORD(w) == EN_CHANGE) self->controls();
        if (msg == WM_COMMAND && HIWORD(w) == BN_CLICKED) self->command(LOWORD(w));
    } catch (const std::exception& e) { SetDlgItemTextW(form, IDC_STATUS, wide(e.what()).c_str()); }
    return FALSE;
}
}
