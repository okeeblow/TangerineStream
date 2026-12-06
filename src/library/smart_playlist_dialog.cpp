#include "library/smart_playlist_dialog.hpp"
#include "host/host_library.hpp"
#include "network/server.hpp"
#include "storage/store.hpp"
#include "resources/resources.h"
#include "ui/dialog_form.hpp"
#include <commdlg.h>
#include <algorithm>
#include <fstream>
#include <future>

namespace tangerine {
namespace {

struct PlaylistEditor {
    const HostLibrary& library;
    Store& store;
    HttpClient& http;
    const std::vector<Server>& accounts;
    const std::string& id;
    Id selected = 0;
    std::string savedId;
    bool autoImported = false;
    HostLibrary::SkinDialogMessage colors = nullptr;
    std::future<SmartPlaylist> reading;
    std::future<std::string> saving;

    std::unique_ptr<ServerApi> connect() {
        if (!store.networkAvailable(selected)) throw Error("Connect to the server to edit its playlists.");
        auto profile = store.server(selected);
        const auto original = std::find_if(accounts.begin(), accounts.end(), [this](const Server& s) { return s.id == selected; });
        if (original == accounts.end() || original->connectionRevision != profile.connectionRevision)
            throw Error("Server settings have changed. Reopen the smart playlist editor.");
        return http.connect(profile);
    }
};

std::filesystem::path chooseRuleFile(HWND owner) {
    wchar_t filename[32768]{};
    OPENFILENAMEW dialog{};
    dialog.lStructSize = sizeof(dialog);
    dialog.hwndOwner = owner;
    dialog.lpstrTitle = L"Load smart playlist rules";
    dialog.lpstrFilter = L"Navidrome smart playlists (*.nsp)\0*.nsp\0All files\0*.*\0";
    dialog.lpstrFile = filename;
    dialog.nMaxFile = std::size(filename);
    dialog.Flags = OFN_EXPLORER | OFN_PATHMUSTEXIST | OFN_FILEMUSTEXIST | OFN_NOCHANGEDIR;
    if (GetOpenFileNameW(&dialog)) return filename;
    if (CommDlgExtendedError()) throw Error("Windows could not open the file picker.");
    return {};
}

SmartPlaylist readRules(const std::filesystem::path& file) {
    std::ifstream input(file, std::ios::binary | std::ios::ate);
    const auto size = input.tellg();
    if (size <= 0 || size > 4 * MiB) throw Error("Choose a readable smart playlist file of up to 4 MiB.");
    std::string bytes(static_cast<size_t>(size), '\0');
    input.seekg(0);
    if (!input.read(bytes.data(), size)) throw Error("Could not read the smart playlist file.");
    return parseSmartPlaylistFile(std::move(bytes), utf8(file.stem().wstring()));
}

void updateSaveButton(HWND hwnd) {
    EnableWindow(GetDlgItem(hwnd, IDOK), GetWindowTextLengthW(GetDlgItem(hwnd, IDC_NAME)) &&
                 GetWindowTextLengthW(GetDlgItem(hwnd, IDC_PLAYLIST_RULES)));
}

void fill(HWND hwnd, const SmartPlaylist& playlist) {
    SetDlgItemTextW(hwnd, IDC_NAME, wide(playlist.name).c_str());
    SetDlgItemTextW(hwnd, IDC_PLAYLIST_COMMENT, wide(playlist.comment).c_str());
    SetDlgItemTextW(hwnd, IDC_PLAYLIST_RULES, wide(playlist.rules).c_str());
    CheckDlgButton(hwnd, IDC_PLAYLIST_PUBLIC, playlist.publicPlaylist ? BST_CHECKED : BST_UNCHECKED);
    updateSaveButton(hwnd);
}

void busy(HWND hwnd, const wchar_t* status) {
    SetDlgItemTextW(hwnd, IDC_STATUS, status);
    EnableWindow(hwnd, FALSE);
    SetTimer(hwnd, 1, 50, nullptr);
}

INT_PTR CALLBACK playlistForm(HWND hwnd, UINT msg, WPARAM w, LPARAM l) {
    auto* editor = reinterpret_cast<PlaylistEditor*>(GetWindowLongPtrW(hwnd, DWLP_USER));
    try {
        if (msg == WM_INITDIALOG) {
            editor = reinterpret_cast<PlaylistEditor*>(l);
            SetWindowLongPtrW(hwnd, DWLP_USER, l);
            editor->colors = editor->library.dialogColors();
            editor->library.skin(hwnd, SKINNEDWND_TYPE_DIALOG, 0);
            for (HWND child = GetWindow(hwnd, GW_CHILD); child; child = GetWindow(child, GW_HWNDNEXT)) {
                wchar_t cls[24]{};
                GetClassNameW(child, cls, std::size(cls));
                auto type = !lstrcmpiW(cls, L"Button") ? SKINNEDWND_TYPE_BUTTON :
                            !lstrcmpiW(cls, L"ComboBox") ? SKINNEDWND_TYPE_COMBOBOX :
                            !lstrcmpiW(cls, L"Edit") ? SKINNEDWND_TYPE_WINDOW : SKINNEDWND_TYPE_STATIC;
                editor->library.skin(child, type, 0);
            }
            for (int id : {IDC_NAME, IDC_PLAYLIST_COMMENT, IDC_PLAYLIST_RULES})
                SendDlgItemMessageW(hwnd, id, EM_SETLIMITTEXT, 4 * MiB, 0);
            for (const auto& server : editor->accounts)
                SendDlgItemMessageW(hwnd, IDC_SERVERS, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(wide(server.name).c_str()));
            SendDlgItemMessageW(hwnd, IDC_SERVERS, CB_SETCURSEL, 0, 0);
            EnableWindow(GetDlgItem(hwnd, IDC_SERVERS), editor->accounts.size() > 1);
            editor->selected = editor->accounts.front().id;
            if (editor->id.empty()) {
                fill(hwnd, {"", "{\r\n  \"all\": [{\"is\": {\"loved\": true}}],\r\n  \"sort\": \"-dateLoved\"\r\n}", ""});
                SetFocus(GetDlgItem(hwnd, IDC_NAME));
            } else {
                SetWindowTextW(GetParent(hwnd), L"Edit smart playlist");
                editor->reading = std::async(std::launch::async, [editor] { return editor->connect()->smartPlaylist(editor->id); });
                busy(hwnd, L"Loading rules...");
            }
            return FALSE;
        }
        if (!editor) return FALSE;
        if (editor->colors && (msg == WM_CTLCOLOREDIT || (msg == WM_CTLCOLORSTATIC && !IsWindowEnabled(reinterpret_cast<HWND>(l)))))
            return editor->colors(hwnd, msg, w, l);
        if (editor->saving.valid() || editor->reading.valid()) {
            if (msg != WM_TIMER || w != 1) return msg == WM_COMMAND;
            using namespace std::chrono_literals;
            const auto state = editor->saving.valid() ? editor->saving.wait_for(0s) : editor->reading.wait_for(0s);
            if (state != std::future_status::ready) return TRUE;
            KillTimer(hwnd, 1);
            EnableWindow(hwnd, TRUE);
            if (editor->saving.valid()) {
                editor->savedId = editor->saving.get();
                EndDialog(GetParent(hwnd), IDOK);
            } else {
                const auto playlist = editor->reading.get();
                editor->autoImported |= playlist.autoImported;
                fill(hwnd, playlist);
                SetDlgItemTextW(hwnd, IDC_STATUS, editor->autoImported ?
                    L"A server scan can restore the rules from the original .nsp file." : L"");
                SetFocus(GetDlgItem(hwnd, IDC_PLAYLIST_RULES));
            }
            return TRUE;
        }
        if (msg != WM_COMMAND) return FALSE;
        switch (LOWORD(w)) {
        case IDCANCEL: EndDialog(GetParent(hwnd), IDCANCEL); return TRUE;
        case IDC_LOAD_RULES: {
            auto file = chooseRuleFile(GetParent(hwnd));
            if (!file.empty()) {
                editor->reading = std::async(std::launch::async, [file] { return readRules(file); });
                busy(hwnd, L"Reading file...");
            }
            return TRUE;
        }
        case IDC_NAME: case IDC_PLAYLIST_RULES:
            if (HIWORD(w) == EN_CHANGE) updateSaveButton(hwnd);
            return TRUE;
        case IDOK: {
            const auto choice = SendDlgItemMessageW(hwnd, IDC_SERVERS, CB_GETCURSEL, 0, 0);
            editor->selected = editor->accounts.at(static_cast<size_t>(choice)).id;
            SmartPlaylist playlist{utf8(dialogText(hwnd, IDC_NAME)), utf8(dialogText(hwnd, IDC_PLAYLIST_RULES)),
                utf8(dialogText(hwnd, IDC_PLAYLIST_COMMENT)), IsDlgButtonChecked(hwnd, IDC_PLAYLIST_PUBLIC) == BST_CHECKED};
            editor->saving = std::async(std::launch::async, [editor, playlist = std::move(playlist)] {
                return editor->connect()->saveSmartPlaylist(editor->id, playlist);
            });
            busy(hwnd, L"Saving playlist...");
            return TRUE;
        }
        }
    } catch (const std::exception& error) {
        SetDlgItemTextW(hwnd, IDC_STATUS, L"");
        MessageBoxW(GetParent(hwnd), wide(error.what()).c_str(), L"Smart playlist", MB_ICONERROR | MB_OK);
        if (editor && !editor->id.empty() && !GetWindowTextLengthW(GetDlgItem(hwnd, IDC_PLAYLIST_RULES)))
            EndDialog(GetParent(hwnd), IDCANCEL);
        return TRUE;
    }
    return FALSE;
}
}

std::optional<BrowseLocation> editSmartPlaylist(HWND owner, HINSTANCE module, const HostLibrary& library,
    Store& store, HttpClient& http, const std::vector<Server>& accounts, const std::string& playlistId) {
    if (accounts.empty()) return {};
    PlaylistEditor editor{library, store, http, accounts, playlistId, 0, {}, false, nullptr, {}, {}};
    const auto result = showDialogForm(owner, IDD_SMART_PLAYLIST,
        {module, IDD_SMART_PLAYLIST_FORM, playlistForm, reinterpret_cast<LPARAM>(&editor)});
    if (result == -1) throw Error("Windows could not open the smart playlist editor.");
    if (result != IDOK) return {};
    return BrowseLocation{BrowseKind::playlistTracks, std::move(editor.savedId), {}, editor.selected};
}
}
