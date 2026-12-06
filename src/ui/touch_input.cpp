#include "ui/touch_input.hpp"
#include <windows.h>
#include <vector>

namespace tangerine {
bool hasTouchOnlyInput() {
    constexpr int convertibleSlateMode = 0x2003;
    const int digitizer = GetSystemMetrics(SM_DIGITIZER);
    if (!(digitizer & NID_READY) || !(digitizer & (NID_INTEGRATED_TOUCH | NID_EXTERNAL_TOUCH)) ||
        GetSystemMetrics(SM_MAXIMUMTOUCHES) < 1 || GetSystemMetrics(convertibleSlateMode) ||
        GetSystemMetrics(SM_REMOTESESSION)) return false;

    // EC-disabled devices can remain listed after folding. Treat them as available.
    UINT count = 0;
    if (GetRawInputDeviceList(nullptr, &count, sizeof(RAWINPUTDEVICELIST)) != 0 || !count) return false;
    std::vector<RAWINPUTDEVICELIST> devices(count);
    const UINT read = GetRawInputDeviceList(devices.data(), &count, sizeof(RAWINPUTDEVICELIST));
    if (!read || read > devices.size()) return false;
    bool touchscreen = false;
    for (UINT i = 0; i < read; ++i) {
        if (devices[i].dwType != RIM_TYPEHID) return false;
        RID_DEVICE_INFO info{};
        UINT bytes = info.cbSize = sizeof(info);
        if (GetRawInputDeviceInfoW(devices[i].hDevice, RIDI_DEVICEINFO, &info, &bytes) != sizeof(info) ||
            info.dwType != RIM_TYPEHID) return false;
        // A touchscreen or pen is positive evidence. Unknown HID collections
        // (including touchpads and vendor-specific receivers) keep the desktop layout.
        if (info.hid.usUsagePage != 0x0d) return false;
        if (info.hid.usUsage == 0x04) touchscreen = true;
        else if (info.hid.usUsage != 0x02) return false;
    }
    return touchscreen;
}
}
