#include "library/backup_dialog.hpp"
#include "resources/resources.h"
#include "host/host_library.hpp"
#include "ui/dialog_form.hpp"
#include <commdlg.h>
#include <cwchar>
#include <iterator>

namespace tangerine {
namespace {

std::optional<std::filesystem::path> chooseFile(HWND owner, bool save, bool passwords = false) {
    wchar_t filename[32768]{};
    const wchar_t* extension = passwords ? L"tsbackup" : L"json";
    if (save) {
        SYSTEMTIME now{};
        GetLocalTime(&now);
        std::swprintf(filename, std::size(filename), L"Tangerine Stream export - %04d-%02d-%02d %02d%02d.%ls",
                      now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute, extension);
    }
    OPENFILENAMEW dialog{};
    dialog.lStructSize = sizeof(dialog);
    dialog.hwndOwner = owner;
    dialog.lpstrFile = filename;
    dialog.nMaxFile = std::size(filename);
    dialog.lpstrTitle = save ? L"Export connections and settings" : L"Import connections and settings";
    dialog.lpstrFilter = L"Tangerine Stream backups (*.json, *.tsbackup)\0*.json;*.tsbackup\0All files\0*.*\0";
    if (save) dialog.lpstrFilter = passwords ? L"Protected backups (*.tsbackup)\0*.tsbackup\0" : L"JSON settings (*.json)\0*.json\0";
    dialog.nFilterIndex = 1;
    dialog.lpstrDefExt = extension;
    dialog.Flags = OFN_EXPLORER | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR |
                   (save ? OFN_OVERWRITEPROMPT : OFN_FILEMUSTEXIST);
    if (save ? GetSaveFileNameW(&dialog) : GetOpenFileNameW(&dialog))
        return std::filesystem::path(filename);
    if (CommDlgExtendedError()) throw Error("Windows could not open the backup file picker.");
    return {};
}

struct Passphrase {
    const HostLibrary& library;
    bool creating;
    std::string text;
    HostLibrary::SkinDialogMessage colors = nullptr;
    ~Passphrase() { SecureZeroMemory(text.data(), text.size()); }
};

INT_PTR CALLBACK phraseProc(HWND hwnd, UINT msg, WPARAM w, LPARAM l) {
    if (msg == WM_INITDIALOG) {
        auto& phrase = *reinterpret_cast<Passphrase*>(l);
        SetWindowLongPtrW(hwnd, DWLP_USER, l);
        phrase.colors = phrase.library.dialogColors();
        phrase.library.skin(hwnd, SKINNEDWND_TYPE_DIALOG, 0);
        for (HWND child = GetWindow(hwnd, GW_CHILD); child; child = GetWindow(child, GW_HWNDNEXT)) {
            wchar_t cls[24]{};
            GetClassNameW(child, cls, std::size(cls));
            const UINT type = !lstrcmpiW(cls, L"Button") ? SKINNEDWND_TYPE_BUTTON :
                              !lstrcmpiW(cls, L"Edit") ? SKINNEDWND_TYPE_WINDOW : SKINNEDWND_TYPE_STATIC;
            phrase.library.skin(child, type, 0);
        }
        for (int id : {IDC_BACKUP_PHRASE, IDC_CONFIRM_PHRASE})
            SendDlgItemMessageW(hwnd, id, EM_SETLIMITTEXT, 512, 0);
        if (phrase.creating) {
            CheckRadioButton(hwnd, IDC_BACKUP_READABLE, IDC_BACKUP_PROTECTED, IDC_BACKUP_READABLE);
            for (int id : {IDC_PHRASE_LABEL, IDC_BACKUP_PHRASE, IDC_CONFIRM_LABEL, IDC_CONFIRM_PHRASE})
                EnableWindow(GetDlgItem(hwnd, id), FALSE);
        }
        EnableWindow(GetDlgItem(hwnd, IDOK), phrase.creating);
        return TRUE;
    }
    auto* phrase = reinterpret_cast<Passphrase*>(GetWindowLongPtrW(hwnd, DWLP_USER));
    if (!phrase) return FALSE;
    if (phrase->colors && (msg == WM_CTLCOLOREDIT ||
        (msg == WM_CTLCOLORSTATIC && !IsWindowEnabled(reinterpret_cast<HWND>(l)))))
        return phrase->colors(hwnd, msg, w, l);
    if (msg != WM_COMMAND) return FALSE;
    if (LOWORD(w) == IDCANCEL) { EndDialog(GetParent(hwnd), IDCANCEL); return TRUE; }
    if (HIWORD(w) != EN_CHANGE && LOWORD(w) != IDOK &&
        LOWORD(w) != IDC_BACKUP_READABLE && LOWORD(w) != IDC_BACKUP_PROTECTED) return FALSE;
    const bool passwords = !phrase->creating || IsDlgButtonChecked(hwnd, IDC_BACKUP_PROTECTED) == BST_CHECKED;
    if (phrase->creating) {
        for (int id : {IDC_PHRASE_LABEL, IDC_BACKUP_PHRASE, IDC_CONFIRM_LABEL, IDC_CONFIRM_PHRASE})
            EnableWindow(GetDlgItem(hwnd, id), passwords);
    }
    wchar_t first[513]{}, second[513]{};
    GetDlgItemTextW(hwnd, IDC_BACKUP_PHRASE, first, std::size(first));
    if (phrase->creating) GetDlgItemTextW(hwnd, IDC_CONFIRM_PHRASE, second, std::size(second));
    const bool valid = !passwords || (*first && (!phrase->creating || !wcscmp(first, second)));
    EnableWindow(GetDlgItem(hwnd, IDOK), valid);
    const bool accept = valid && LOWORD(w) == IDOK;
    if (accept && passwords) phrase->text = utf8(first);
    SecureZeroMemory(first, sizeof(first));
    SecureZeroMemory(second, sizeof(second));
    if (accept) EndDialog(GetParent(hwnd), IDOK);
    return TRUE;
}

bool askPhrase(HWND owner, HINSTANCE module, Passphrase& phrase) {
    const int frame = phrase.creating ? IDD_EXPORT_BACKUP : IDD_BACKUP_PHRASE;
    const int form = phrase.creating ? IDD_EXPORT_BACKUP_FORM : IDD_BACKUP_PHRASE_FORM;
    const auto result = showDialogForm(owner, frame, {module, form, phraseProc, reinterpret_cast<LPARAM>(&phrase)});
    if (result == -1) throw Error("Windows could not open the passphrase dialog.");
    return result == IDOK;
}

} // namespace

std::optional<ConnectionBackup> importConnections(HWND owner, HINSTANCE module, const HostLibrary& library) {
    auto file = chooseFile(owner, false);
    if (!file) return {};
    auto bytes = readBackupFile(*file);
    Passphrase phrase{library, false, {}};
    if (protectedBackup(bytes) && !askPhrase(owner, module, phrase)) return {};
    return decodeBackup(std::move(bytes), phrase.text);
}

void exportConnections(HWND owner, HINSTANCE module, const HostLibrary& library,
                       const std::function<ConnectionBackup(bool)>& settings) {
    Passphrase phrase{library, true, {}};
    if (!askPhrase(owner, module, phrase)) return;
    const bool passwords = !phrase.text.empty();
    auto backup = settings(passwords);
    auto file = chooseFile(owner, true, passwords);
    if (file) writeBackupFile(*file, backup, phrase.text);
}

} // namespace tangerine
