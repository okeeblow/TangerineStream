#pragma once

#include <windows.h>

class ComponentAPI;
namespace tangerine::winamp3 {
inline constexpr GUID setupWindowId{0x1b0b67eb,0xfb37,0x45f8,{0x86,0xbd,0x52,0xdb,0xb6,0xa0,0x30,0x19}};
class Profiles;
void openServerSetup(ComponentAPI* host, HINSTANCE module, Profiles& profiles, void (*changed)());
void closeServerSetup();
}
