#pragma once

#include <windows.h>

namespace tangerine {

bool listCanScroll(HWND list, int bar);
int listViewportWidth(HWND list);
void attachListScrollbars(HWND list);
bool handleSkinnedListTouch(HWND list, UINT msg, WPARAM w, LPARAM l);
void setTouchListLayout(HWND list, bool touch, bool albumRows);

}
