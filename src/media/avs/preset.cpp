#include <windows.h>
#include <cstring>
#include <cwchar>

// The original AVS SDK's inline blend functions use the Windows min macro.
#ifndef min
#define min(a, b) ((a) < (b) ? (a) : (b))
#endif
#include "avs_ape.h"

namespace {
constexpr wchar_t preset[] = L"Yellow Black And Rectangular.avs";

bool supportsSuperScope(const APEinfo* api) {
    // Identify the renderer calling us, not another AVS DLL loaded by Preferences.
    HMODULE renderer = nullptr;
    if (!api || api->ver < 1 || !api->allocVM ||
        !GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(api->allocVM), &renderer)) return false;
    return renderer == GetModuleHandleW(L"vis_avs_282.dll") ||
           renderer == GetModuleHandleW(L"vis_avs_283.dll");
}

void publish(HINSTANCE plugin, bool supported) {
    wchar_t path[MAX_PATH];
    const DWORD length = GetModuleFileNameW(plugin, path, MAX_PATH);
    if (!length || length >= MAX_PATH) return;
    auto separator = std::wcsrchr(path, L'\\');
    if (!separator || separator + 1 - path + _countof(preset) > MAX_PATH) return;
    std::wcscpy(separator + 1, preset);

    auto resource = FindResourceW(plugin, MAKEINTRESOURCEW(1), RT_RCDATA);
    if (!resource) return;
    const DWORD size = SizeofResource(plugin, resource);
    const auto bytes = static_cast<const BYTE*>(LockResource(LoadResource(plugin, resource)));
    if (!bytes || !size) return;

    // All AVS versions scan the same directory. Only manage the exact bundled
    // copy: AVS saves edits in place and the listener may also have a namesake.
    HANDLE file = CreateFileW(path, supported ? GENERIC_WRITE | DELETE : GENERIC_READ | DELETE,
                              0, nullptr, supported ? CREATE_NEW : OPEN_EXISTING,
                              FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (file == INVALID_HANDLE_VALUE) return;
    bool discard = false;
    if (supported) {
        DWORD written = 0;
        discard = !WriteFile(file, bytes, size, &written, nullptr) || written != size;
    } else {
        LARGE_INTEGER lengthOnDisk{};
        discard = GetFileSizeEx(file, &lengthOnDisk) && lengthOnDisk.QuadPart == size;
        for (DWORD offset = 0; discard && offset < size;) {
            BYTE block[4096];
            const DWORD count = size - offset < sizeof(block) ? size - offset : sizeof(block);
            DWORD read = 0;
            discard = ReadFile(file, block, count, &read, nullptr) && read == count &&
                      !std::memcmp(block, bytes + offset, count);
            offset += count;
        }
    }
    if (discard) {
        FILE_DISPOSITION_INFO disposition{TRUE};
        SetFileInformationByHandle(file, FileDispositionInfo, &disposition, sizeof(disposition));
    }
    CloseHandle(file);
}
} // namespace

// AVS calls SetExtInfo before building its preset list. No additional effect
// belongs in the editor: the preset uses the renderer's own SuperScopes.
extern "C" __declspec(dllexport) void _AVS_APE_SetExtInfo(HINSTANCE plugin, APEinfo* api) {
    publish(plugin, supportsSuperScope(api));
}

extern "C" __declspec(dllexport) int _AVS_APE_RetrFunc(HINSTANCE, char**, int*) {
    return 0;
}
