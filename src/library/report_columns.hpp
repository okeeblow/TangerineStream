#pragma once
#include "library/library_view.hpp"
#include <windows.h>

namespace tangerine {

// Measurements belong to the open table. Changing its selection only replaces the rows.
struct ReportColumns {
    using Cell = std::function<std::wstring(int, std::string_view)>;
    std::vector<std::string> visible;
    void fit(HWND list, const Columns& fields, const std::vector<std::string>& configured, const ColumnPolicy& policy,
             int rowCount, bool albumTracks, bool filter, const Cell& cell);

  private:
    UINT dpi = 0;
    HFONT font = nullptr;
    bool measured = false;
    std::map<std::string, int> headerWidth, contentWidth, appliedWidth, manualWidth;
};
void setListHeader(HWND list, const Columns& fields, const std::vector<std::string>& keys);
}
