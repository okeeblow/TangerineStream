#pragma once

#include "network/server.hpp"

namespace tangerine {
// Returns false when the route does not serve events. stop cancels an idle read.
bool readEventStream(const std::wstring& host, INTERNET_PORT port, bool secure, const std::wstring& target,
                     const std::wstring& headers, HANDLE stop,
                     const std::function<void(const std::string&, const std::string&)>& receive);
}
