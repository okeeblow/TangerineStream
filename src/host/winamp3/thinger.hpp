#pragma once

#include <filesystem>
#include <windows.h>

class ComponentAPI;

namespace tangerine::winamp3 {

void registerThinger(ComponentAPI* host);
void loadThingerSkin(HINSTANCE module, const std::filesystem::path& profile);
void connectThinger(HWND receiver, UINT attach, UINT library, UINT setup);
void attachThingerButtons();
void disconnectThinger();
void unregisterThinger();

}
