#pragma once

#include "storage/connection_backup.hpp"
#include <windows.h>
#include <functional>
#include <optional>

namespace tangerine {

class HostLibrary;

std::optional<ConnectionBackup> importConnections(HWND owner, HINSTANCE module, const HostLibrary& library);
void exportConnections(HWND owner, HINSTANCE module, const HostLibrary& library,
                       const std::function<ConnectionBackup(bool)>& settings);

} // namespace tangerine
