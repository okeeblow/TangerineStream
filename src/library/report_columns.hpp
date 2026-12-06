#pragma once
#include "library/library_view.hpp"
#include <windows.h>

namespace tangerine {

struct ReportContext {
    BrowseKind kind;
    std::string_view summaryField;
    std::string sortField;
    std::vector<std::string> groupFields;
    std::wstring artist, genre;
    bool serverHasDiscNumbers = false;
};

struct ReportColumns {
    using Cell = std::function<std::wstring(int, std::string_view)>;
    using TrackAt = std::function<const Track&(int)>;
    std::vector<std::string> visible;
    std::vector<std::string> visibleSettings() const;
    void fieldsChanged() { headerWidth.clear(); rowsChanged(); }
    void rowsChanged();
    std::vector<std::string> defaultVisible(const Columns& fields, const ReportContext& context) const;
    std::vector<std::string> defaultPriority(const Columns& fields, const ReportContext& context) const;
    void fit(HWND list, const Columns& fields, const std::vector<std::string>& configured, const ColumnPolicy& policy,
             int rowCount, const ReportContext& context, const Cell& cell, const TrackAt& trackAt);

  private:
    struct Order {
        std::vector<std::string> identity, metadata;
        std::string sortField;
        bool albumSequence = false;
    };
    void measure(HWND list, const Columns& fields, int rowCount, const ReportContext& context, const Cell& cell,
                 const TrackAt& trackAt);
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
    std::vector<std::string> filenameFields;
    std::map<std::string, std::wstring> firstValue;
    std::set<std::string> varying;
    std::map<std::string, int> headerWidth, contentWidth, appliedWidth, manualWidth;
};
void setListHeader(HWND list, const Columns& fields, const std::vector<std::string>& keys);
}
