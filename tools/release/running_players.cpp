#include "running_players.hpp"
#include "host/player_sdk.hpp"
#include <Winamp/wa_msgids.h>
#include <commctrl.h>
#include <tlhelp32.h>
#include <algorithm>
#include <memory>
#include <string>

namespace {
struct CloseHandleOnExit {
    void operator()(HANDLE handle) const { CloseHandle(handle); }
};
using Handle = std::unique_ptr<void, CloseHandleOnExit>;

struct PlayerWindow {
    HANDLE process;
    HWND main = nullptr;
};

BOOL CALLBACK find_transport(HWND window, LPARAM param) {
    auto& player = *reinterpret_cast<PlayerWindow*>(param);
    DWORD pid;
    GetWindowThreadProcessId(window, &pid);
    wchar_t name[64];
    if (pid == GetProcessId(player.process) && GetClassNameW(window, name, ARRAYSIZE(name)) &&
        lstrcmpW(name, L"Winamp v1.x") == 0) {
        player.main = window;
        return FALSE;
    }
    return TRUE;
}

int playback_state(const PlayerWindow& player) {
    DWORD pid = 0;
    DWORD_PTR state;
    if (player.main && GetWindowThreadProcessId(player.main, &pid) && pid == GetProcessId(player.process) &&
        SendMessageTimeoutW(player.main, WM_WA_IPC, 0, IPC_ISPLAYING,
                            SMTO_ABORTIFHUNG | SMTO_BLOCK, 500, &state))
        return static_cast<int>(state);
    return -1;
}

constexpr int close_player = 100;
HRESULT CALLBACK wait_for_player(HWND dialog, UINT message, WPARAM button, LPARAM, LONG_PTR context) {
    const auto& player = *reinterpret_cast<PlayerWindow*>(context);
    if (message == TDN_TIMER && WaitForSingleObject(player.process, 0) == WAIT_OBJECT_0)
        SendMessageW(dialog, TDM_CLICK_BUTTON, IDRETRY, 0);
    if (message == TDN_BUTTON_CLICKED && button == close_player) {
        // Playback or the player window may have changed while the prompt was open.
        bool closing = playback_state(player) == 0 && PostMessageW(player.main, WM_COMMAND, WINAMP_FILE_QUIT, 0);
        SendMessageW(dialog, TDM_ENABLE_BUTTON, close_player, FALSE);
        SendMessageW(dialog, TDM_SET_ELEMENT_TEXT, TDE_MAIN_INSTRUCTION, reinterpret_cast<LPARAM>(
            closing ? L"Waiting for the player to close" : L"Close the player to continue"));
        return S_FALSE;
    }
    return S_OK;
}

bool ask_to_close(HWND owner, const PlayerUpdate& target, HANDLE process) {
    PlayerWindow player{process};
    EnumWindows(find_transport, reinterpret_cast<LPARAM>(&player));
    int state = playback_state(player);
    std::wstring title = std::wstring(target.display_name) + L" is running";
    std::wstring text;
    if (state == 1) text += L"Music is playing.\n";
    if (state == 3) text += L"Playback is paused.\n";
    text += L"Setup continues when the player closes.";

    const TASKDIALOG_BUTTON buttons[] = {
        {close_player, L"Close player"}, {IDRETRY, L"Check again"}, {IDCANCEL, L"Back"}
    };
    TASKDIALOGCONFIG dialog{sizeof(dialog)};
    dialog.hwndParent = owner;
    dialog.dwFlags = TDF_CALLBACK_TIMER | TDF_ALLOW_DIALOG_CANCELLATION | TDF_POSITION_RELATIVE_TO_WINDOW;
    dialog.pszWindowTitle = L"Tangerine Stream Setup";
    dialog.pszMainIcon = TD_INFORMATION_ICON;
    dialog.pszMainInstruction = title.c_str();
    dialog.pszContent = text.c_str();
    dialog.pszExpandedInformation = target.folder.c_str();
    dialog.pszCollapsedControlText = L"Show player folder";
    dialog.pszExpandedControlText = L"Hide player folder";
    dialog.pButtons = state == 0 ? buttons : buttons + 1;
    dialog.cButtons = state == 0 ? ARRAYSIZE(buttons) : ARRAYSIZE(buttons) - 1;
    dialog.nDefaultButton = IDCANCEL;
    dialog.pfCallback = wait_for_player;
    dialog.lpCallbackData = reinterpret_cast<LONG_PTR>(&player);
    int result = IDCANCEL;
    return SUCCEEDED(TaskDialogIndirect(&dialog, &result, nullptr, nullptr)) && result == IDRETRY;
}

enum class Check { ready, retry, back };

Check check_processes(HWND owner, const std::vector<PlayerUpdate>& targets) {
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE) {
        return MessageBoxW(owner, L"Setup could not check which players are running.",
            L"Tangerine Stream Setup", MB_RETRYCANCEL | MB_ICONINFORMATION) == IDRETRY ? Check::retry : Check::back;
    }
    Handle processes(snapshot);
    PROCESSENTRY32W entry{sizeof(entry)};
    if (!Process32FirstW(snapshot, &entry)) return Check::ready;
    do {
        for (const auto& target : targets) {
            auto matches = [&](PCWSTR name) { return lstrcmpiW(name, entry.szExeFile) == 0; };
            if (std::none_of(target.executable_names.begin(), target.executable_names.end(), matches)) continue;
            Handle process(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, entry.th32ProcessID));
            wchar_t path[32768];
            DWORD length = ARRAYSIZE(path);
            if (!process || !QueryFullProcessImageNameW(process.get(), 0, path, &length)) continue;
            if (CompareStringOrdinal((target.folder / entry.szExeFile).c_str(), -1, path, -1, TRUE) != CSTR_EQUAL)
                continue;
            return ask_to_close(owner, target, process.get()) ? Check::retry : Check::back;
        }
    } while (Process32NextW(snapshot, &entry));
    return Check::ready;
}

Check check_files(HWND owner, const std::vector<PlayerUpdate>& targets) {
    for (const auto& target : targets) {
        for (const auto& path : target.destination_files) {
            HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ,
                                      nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (file != INVALID_HANDLE_VALUE) {
                CloseHandle(file);
                continue;
            }
            DWORD error = GetLastError();
            if (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND) continue;
            std::wstring text = error == ERROR_SHARING_VIOLATION || error == ERROR_LOCK_VIOLATION
                ? L"Close the application using this file, then click Retry."
                : L"Setup needs write access to this file. Close any application using it and check the folder permissions.";
            text += L"\n\n" + path.wstring();
            return MessageBoxW(owner, text.c_str(), target.display_name, MB_RETRYCANCEL | MB_ICONINFORMATION)
                == IDRETRY ? Check::retry : Check::back;
        }
    }
    return Check::ready;
}
}

bool players_ready_to_update(HWND owner, const std::vector<PlayerUpdate>& targets) {
    Check result;
    do {
        result = check_processes(owner, targets);
        if (result == Check::ready) result = check_files(owner, targets);
    } while (result == Check::retry);
    return result == Check::ready;
}
