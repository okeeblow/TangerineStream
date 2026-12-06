#include "library/report_columns.hpp"
#include "ui/dpi.hpp"
#include <commctrl.h>
#include <algorithm>

namespace tangerine {
void setListHeader(HWND list, const Columns& fields, const std::vector<std::string>& keys) {
    int count = Header_GetItemCount(ListView_GetHeader(list));
    while (count > static_cast<int>(keys.size())) ListView_DeleteColumn(list, --count);
    for (int i = 0; i < static_cast<int>(keys.size()); ++i) {
        const auto* f = findColumn(fields, keys[i]);
        if (!f) continue;
        LVCOLUMNW column{};
        column.mask = LVCF_TEXT | LVCF_SUBITEM;
        column.iSubItem = i;
        column.pszText = const_cast<wchar_t*>(f->label);
        if (i < count)
            ListView_SetColumn(list, i, &column);
        else
            ListView_InsertColumn(list, i, &column);
    }
}

void ReportColumns::fit(HWND list, const Columns& fields, const std::vector<std::string>& configured,
                        const ColumnPolicy& policy, int rowCount, bool albumTracks, bool filter, const Cell& cell) {
    if (fields.empty()) return;
    const auto currentFont = reinterpret_cast<HFONT>(SendMessageW(list, WM_GETFONT, 0, 0));
    const auto currentDpi = windowDpi(list);
    if (dpi != currentDpi || font != currentFont) {
        dpi = currentDpi;
        font = currentFont;
        headerWidth.clear();
        contentWidth.clear();
        measured = false;
        appliedWidth.clear();
        manualWidth.clear();
    }
    const bool sample = !measured && rowCount > (filter ? 1 : 0);
    if (headerWidth.empty() || sample) {
        HDC dc = GetDC(list);
        const auto prior = SelectObject(dc, font);
        auto extent = [&](std::wstring_view text) {
            SIZE size{};
            GetTextExtentPoint32W(dc, text.data(), static_cast<int>(text.size()), &size);
            return static_cast<int>(size.cx);
        };
        const int first = std::clamp(ListView_GetTopIndex(list), 0, std::max(0, rowCount - 1));
        const int end = std::min(rowCount, first + std::clamp(ListView_GetCountPerPage(list) + 1, 32, 128));
        for (const auto& field : fields) {
            headerWidth[field.key] = extent(field.label) + MulDiv(18, dpi, 96);
            if (!sample) continue;
            for (int i = first; i < end; ++i) {
                const auto text = cell(i, field.key);
                if (text.empty()) continue;
                auto& width = contentWidth[field.key];
                width = std::max(width, extent(text) + MulDiv(12, dpi, 96));
            }
        }
        SelectObject(dc, prior);
        ReleaseDC(list, dc);
        measured = sample;
    }
    RECT outer{};
    GetWindowRect(list, &outer);
    // Always budget for the scrollbar so selecting a shorter album leaves its headers still.
    const int width = std::max(0L, outer.right - outer.left - systemMetricForDpi(SM_CXVSCROLL, dpi) - 2);
    const std::string title = fields.front().key;
    auto preferred = [&](const std::string& key) {
        if (auto custom = manualWidth.find(key); custom != manualWidth.end()) return custom->second;
        auto value = contentWidth.find(key);
        const int fallback = key == title ? MulDiv(140, dpi, 96) : 0;
        return std::max(headerWidth.at(key), value == contentWidth.end() ? fallback : value->second);
    };
    // Keep widths set by dragging a native header divider for the life of the table.
    for (int i = 0; i < static_cast<int>(visible.size()); ++i) {
        auto previous = appliedWidth.find(visible[i]);
        const int actual = ListView_GetColumnWidth(list, i);
        if (previous != appliedWidth.end() && previous->second != actual && actual > 0)
            manualWidth[visible[i]] = actual;
    }
    auto contains = [](const auto& keys, const auto& key) {
        return std::find(keys.begin(), keys.end(), key) != keys.end();
    };
    std::vector<std::string> next;
    int used = 0;
    auto add = [&](const std::string& key, bool required) {
        if (!headerWidth.count(key) || contains(next, key) || (key != title && contains(policy.hidden, key))) return;
        const int pixels = preferred(key);
        if (!required && (!contentWidth.count(key) || pixels > width - used)) return;
        next.push_back(key);
        // A single long title still leaves room for useful metadata.
        used += key == title && !manualWidth.count(key) ? std::min(pixels, std::max(MulDiv(110, dpi, 96), width / 2))
                                                        : pixels;
    };
    if (!policy.automatic) {
        next = configured;
    } else {
        if (albumTracks) add("track", true);
        add(title, true);
        if (!filter && contains(configured, std::string("duration_seconds"))) add("duration_seconds", true);
        for (const auto& key : policy.pinned) add(key, true);
        if (albumTracks) {
            for (const char* key :
                 {"year", "artist", "format", "genre", "disc", "cache", "rating_fraction", "playCount"})
                add(key, false);
        } else {
            for (const auto& key : configured) add(key, false);
            for (const char* key : {"year", "songCount", "duration_seconds", "genre", "format", "playCount",
                                    "rating_fraction", "created", "played"})
                add(key, false);
        }
    }
    if (next.empty()) next.push_back(title);
    if (next != visible) {
        visible = next;
        setListHeader(list, fields, visible);
    }
    int others = 0;
    for (const auto& key : visible)
        if (key != title) others += preferred(key);
    for (int i = 0; i < static_cast<int>(visible.size()); ++i) {
        const auto& key = visible[i];
        int pixels = preferred(key);
        if (key == title && !manualWidth.count(key)) {
            const int minimum = std::max(headerWidth.at(key), MulDiv(68, dpi, 96));
            pixels = std::clamp(width - others, minimum, std::max(pixels, minimum));
        }
        if (ListView_GetColumnWidth(list, i) != pixels) ListView_SetColumnWidth(list, i, pixels);
        appliedWidth[key] = pixels;
    }
}
}
