#pragma once
#include "library/library_view.hpp"
#include <windows.h>

namespace tangerine {

struct ReportContext {
    BrowseKind kind;
    std::string_view summaryField, sortField;
    std::vector<std::string> groupFields;
    std::wstring artist, genre;
    bool serverHasDiscNumbers = false;
};

// Measurements belong to the open table. Changing its selection only replaces the rows.
struct ReportColumns {
    using Cell = std::function<std::wstring(int, std::string_view)>;
    std::vector<std::string> visible;
    void fit(HWND list, const Columns& fields, const std::vector<std::string>& configured, const ColumnPolicy& policy,
             int rowCount, const ReportContext& context, const Cell& cell);

  private:
    struct Order {
        std::vector<std::string> identity, metadata;
        std::string sortField;
        bool albumSequence = false;
    };
    void measure(HWND list, const Columns& fields, int rowCount, const ReportContext& context, const Cell& cell);
    Order columnOrder(const ReportContext& context) const;
    UINT dpi = 0;
    HFONT font = nullptr;
    bool measured = false;
    bool distinctCredits = false, distinctCounts = false;
    bool includeDisc = false;
    std::map<std::string, std::wstring> firstValue;
    std::set<std::string> varying;
    std::map<std::string, int> headerWidth, contentWidth, appliedWidth, manualWidth;
};
void setListHeader(HWND list, const Columns& fields, const std::vector<std::string>& keys);
}
