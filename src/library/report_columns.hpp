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

struct ReportColumns {
    using Cell = std::function<std::wstring(int, std::string_view)>;
    std::vector<std::string> visible;
    void rowsChanged();
    std::vector<std::string> defaultVisible(const Columns& fields, const ReportContext& context) const;
    std::vector<std::string> defaultPriority(const Columns& fields, const ReportContext& context) const;
    void fit(HWND list, const Columns& fields, const std::vector<std::string>& configured, const ColumnPolicy& policy,
             int rowCount, const ReportContext& context, const Cell& cell);

  private:
    struct Order {
        std::vector<std::string> identity, metadata;
        std::string sortField;
        bool albumSequence = false;
    };
    void measure(HWND list, const Columns& fields, int rowCount, const ReportContext& context, const Cell& cell);
    Order columnOrder(const ReportContext& context, bool allFields = false) const;
    struct Layout {
        std::vector<std::string> keys;
        std::map<std::string, int> widths;
    };
    Layout layout(const Columns& fields, const std::vector<std::string>& configured, const ColumnPolicy& policy,
                  const ReportContext& context) const;
    int viewportWidth = 0;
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
