#pragma once

#include "host/player_sdk.hpp"
#include <objbase.h>
#include <cstdint>

// The 5.55 header supplies a pre-stdint MSVC typedef for plain char. Modern
// MSVC defines int8_t as signed char. Isolate the obsolete typedef in that header.
#ifdef _MSC_VER
#define int8_t wasabi_legacy_int8
#include <bfc/platform/types.h>
#undef int8_t
#endif
#include <api/service/api_service.h>

namespace tangerine {
inline api_service* hostApiServices(HWND player) {
    const auto services = static_cast<UINT_PTR>(SendMessageW(player, WM_WA_IPC, 0, IPC_GET_API_SERVICE));
    return services > 1 ? reinterpret_cast<api_service*>(services) : nullptr;
}
} // namespace tangerine
