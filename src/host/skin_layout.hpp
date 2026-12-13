#pragma once

#include "host/sdk_services.hpp"
#include <api/service/waservicefactory.h>

namespace tangerine {

// The packaged SDK omits Wasabi's api_wnd.h and api_window.h. Look up the
// skin's layout by its top-level HWND, not the embedded child dialog.
template<class Action>
bool withSkinLayout(HWND player, HWND frame, Action apply) {
    constexpr GUID windowService = {0xabb8fbc7, 0x6255, 0x4d41, {0xac,0xab,0xd3,0xd6,0x1d,0xdd,0x74,0xee}};
    constexpr int rootWndFromOSHandle = 65;
    auto* services = hostApiServices(player);
    auto* factory = services ? services->service_getServiceByGuid(windowService) : nullptr;
    auto* windows = factory ? static_cast<Dispatchable*>(factory->getInterface(FALSE)) : nullptr;
    if (!windows) return false;
    Dispatchable* layout = nullptr;
    void* handleArgs[] = {&frame};
    windows->_dispatch(rootWndFromOSHandle, &layout, handleArgs, 1);
    const bool applied = layout && apply(layout);
    factory->releaseInterface(windows);
    return applied;
}
}
