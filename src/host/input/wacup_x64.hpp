#pragma once

#include <windows.h>
#include <cstddef>
#include <cstdint>

namespace tangerine::wacup {

// WACUP 1.99.57.25464, checked against the AMD64 Musepack and AdPlug inputs.
// https://github.com/WACUP/in_mpc/blob/f58a455b6b9ef6f1c956e27b3d01dc3061897c18/in_mpc.cpp#L83
// The decoder owns the output interface. Tangerine only lends it the host's pointer.
struct OutputModule;
inline constexpr std::uint32_t inputVersion = 0xff000102;

struct InputModule {
    std::uint32_t version;
    std::uint32_t features;
    const wchar_t* description;
    HWND hMainWindow;
    HINSTANCE hDllInstance;
    const wchar_t* FileExtensions;
    int is_seekable;
    int UsesOutputPlug;
    void (*Config)(HWND);
    void (*About)(HWND);
    int (*Init)();
    void (*Quit)();
    void (*GetFileInfo)(const wchar_t*, wchar_t*, int*);
    int (*InfoBox)(const wchar_t*, HWND);
    int (*IsOurFile)(const wchar_t*);
    int (*Play)(const wchar_t*, int startMilliseconds);
    void (*SetPause)(int paused);
    int (*IsPaused)();
    void (*Stop)();
    int (*GetLength)();
    int (*GetOutputTime)();
    void (*SetOutputTime)(int);
    void (*SetVolume)(int);
    void (*SetPan)(int);
    void* hostAudioCallbacks[6];
    OutputModule* outMod;
    void* service;
    void (*GetFileExtensions)();
    void* optionalFields[3];
};

static_assert(offsetof(InputModule, Play) == 0x68);
static_assert(offsetof(InputModule, SetPause) == 0x70);
static_assert(offsetof(InputModule, Stop) == 0x80);
static_assert(offsetof(InputModule, outMod) == 0xe0);
static_assert(offsetof(InputModule, GetFileExtensions) == 0xf0);

void configureInput(InputModule& input, decltype(InputModule::Init) init,
                    decltype(InputModule::Play) play, decltype(InputModule::SetPause) setPause);

} // namespace tangerine::wacup
