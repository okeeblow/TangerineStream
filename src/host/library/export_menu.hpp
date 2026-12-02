#pragma once

#include "host/ml_sdk.hpp"
#include <string>

namespace tangerine::wacup {

// WACUP supplies the Library, Import and Export menus in the build callback
// and the selected command ID in the command callback.
constexpr int libraryMenuBuild = 0x427;
constexpr int libraryMenuCommand = 0x428;

class LibraryExportMenu {
public:
    void populate(HWND player, HMENU menu) {
        remove();
        if (!IsMenu(menu)) return;
        if (!command_) {
            const auto id = SendMessageW(player, WM_WA_IPC, 0, IPC_REGISTER_LOWORD_COMMAND);
            if (id <= 1 || id > 0xffff) return;
            command_ = static_cast<WORD>(id);
        }
        const int length = GetMenuStringW(menu, unavailableCommand, nullptr, 0, MF_BYCOMMAND);
        if (length > 0) {
            unavailableLabel_.resize(length + 1);
            const int copied = GetMenuStringW(menu, unavailableCommand, unavailableLabel_.data(),
                                              length + 1, MF_BYCOMMAND);
            unavailableLabel_.resize(copied);
        }
        if (AppendMenuW(menu, MF_STRING, command_, L"&Tangerine Stream connections and settings...")) {
            menu_ = menu;
            if (!unavailableLabel_.empty()) DeleteMenu(menu, unavailableCommand, MF_BYCOMMAND);
        }
    }

    bool owns(INT_PTR command) const { return command_ && command == command_; }

    void remove() {
        // WACUP reuses this menu across views and plug-in enable/disable.
        if (menu_ && DeleteMenu(menu_, command_, MF_BYCOMMAND) &&
            !GetMenuItemCount(menu_) && !unavailableLabel_.empty())
            AppendMenuW(menu_, MF_STRING | MF_DISABLED, unavailableCommand, unavailableLabel_.c_str());
        menu_ = nullptr;
        unavailableLabel_.clear();
    }

private:
    static constexpr UINT unavailableCommand = 22999; // WACUP's localized empty Export entry
    WORD command_ = 0;
    HMENU menu_ = nullptr;
    std::wstring unavailableLabel_;
};

} // namespace tangerine::wacup
