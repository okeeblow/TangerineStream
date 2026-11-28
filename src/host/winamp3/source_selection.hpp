#pragma once

#include <string>
#include <vector>

class ComponentAPI;
class RootWnd;

namespace tangerine::winamp3 {
struct SourceQuery {
    std::string label;
    std::string query;
};

bool selectSourceRows(ComponentAPI* host, RootWnd* library, const std::vector<SourceQuery>& enabled);
void detachSourceSelection(bool restoreSingle = false);
}
