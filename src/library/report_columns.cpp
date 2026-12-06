#include "library/report_columns.hpp"
#include "library/filename_columns.hpp"
#include "ui/dpi.hpp"
#include <commctrl.h>
#include <algorithm>

namespace tangerine {
void setListHeader(HWND list, const Columns& fields, const std::vector<std::string>& keys) {
    int count = Header_GetItemCount(ListView_GetHeader(list));
    while (count > static_cast<int>(keys.size())) ListView_DeleteColumn(list, --count);
    for (int i = 0; i < static_cast<int>(keys.size()); ++i) {
        const auto* f = findColumn(fields, keys[i]);
        if (!f && !isFilenameField(keys[i])) continue;
        LVCOLUMNW column{};
        column.mask = LVCF_TEXT | LVCF_SUBITEM;
        column.iSubItem = i;
        column.pszText = const_cast<wchar_t*>(f ? f->label.c_str() : L"");
        if (i < count)
            ListView_SetColumn(list, i, &column);
        else
            ListView_InsertColumn(list, i, &column);
    }
}

void ReportColumns::rowsChanged() {
    contentWidth.clear();
    filenameFields.clear();
    firstValue.clear();
    varying.clear();
    distinctCredits = distinctCounts = includeDisc = false;
    measured = false;
}

void ReportColumns::measure(HWND list, const Columns& fields, int rowCount, const ReportContext& context, const Cell& cell,
                            const TrackAt& trackAt) {
    const auto currentFont = reinterpret_cast<HFONT>(SendMessageW(list, WM_GETFONT, 0, 0));
    const auto currentDpi = windowDpi(list);
    if (dpi != currentDpi || font != currentFont) {
        dpi = currentDpi;
        font = currentFont;
        headerWidth.clear();
        rowsChanged();
        appliedWidth.clear();
        manualWidth.clear();
    }
    const bool summary = !context.summaryField.empty();
    const bool sample = !measured && rowCount > (summary ? 1 : 0);
    if (headerWidth.empty() || sample) {
        HDC dc = GetDC(list);
        const auto prior = SelectObject(dc, font);
        auto extent = [&](std::wstring_view text) {
            SIZE size{};
            GetTextExtentPoint32W(dc, text.data(), static_cast<int>(text.size()), &size);
            return static_cast<int>(size.cx);
        };
        // The first filter row totals every group and has no metadata of its own.
        const int firstRow = summary ? 1 : 0;
        const bool wholeList = rowCount <= 128;
        const int first = wholeList ? firstRow : std::clamp(ListView_GetTopIndex(list), firstRow, rowCount - 1);
        const int sampleSize = wholeList ? rowCount : std::clamp(ListView_GetCountPerPage(list) + 1, 32, 128);
        // Eligibility is a property of every track in this result, even when widths are sampled.
        int longestPatternRow = first;
        if (sample && trackAt) {
            size_t maxParts = 0;
            for (int i = 0; i < rowCount; ++i) {
                const auto parts = filenameParts(untaggedFilename(trackAt(i)));
                if (parts.empty()) {
                    maxParts = 0;
                    break;
                }
                if (parts.size() > maxParts) {
                    maxParts = parts.size();
                    longestPatternRow = i;
                }
            }
            for (size_t i = 1; i < maxParts; ++i)
                filenameFields.emplace_back(std::string(filenameFieldPrefix) + std::to_string(i - 1));
            if (maxParts) filenameFields.emplace_back(filenameTitleField);
            for (const auto& key : filenameFields) headerWidth[key] = MulDiv(24, dpi, 96);
        }
        for (const auto& field : fields)
            headerWidth[field.key] = extent(field.label) + MulDiv(18, dpi, 96);
        auto measureFilename = [&](int row) {
            const auto parts = filenameParts(untaggedFilename(trackAt(row)));
            for (size_t j = 0; j < parts.size(); ++j) {
                auto& pixels = contentWidth[j + 1 == parts.size() ? filenameFields.back() : filenameFields[j]];
                pixels = std::max(pixels, extent(wide(parts[j])) + MulDiv(12, dpi, 96));
            }
        };
        if (!filenameFields.empty()) {
            const int end = first + std::min(sampleSize, rowCount - first);
            for (int i = first; i < end; ++i) measureFilename(i);
            if (longestPatternRow < first || longestPatternRow >= end) measureFilename(longestPatternRow);
        }
        auto measureRows = [&](int start) {
            const int end = start + std::min(sampleSize, rowCount - start);
            for (const auto& field : fields) for (int i = start; i < end; ++i) {
                const auto text = cell(i, field.key);
                if (std::string_view(field.key) == "albumArtist" && text != cell(i, "artist")) distinctCredits = true;
                if (text.empty()) continue;
                const auto [firstText, fresh] = firstValue.try_emplace(field.key, text);
                if (!fresh && firstText->second != text) varying.insert(field.key);
                if (std::string_view(field.key) == "items" && text != cell(i, "songCount")) distinctCounts = true;
                auto& width = contentWidth[field.key];
                width = std::max(width, extent(text) + MulDiv(12, dpi, 96));
            }
        };
        if (sample) {
            measureRows(first);
            // An opening page can lack credits that are already in memory. Measure
            // one more window for each missing identifier we find in the loaded tracks.
            const bool tracks = findColumn(fields, "album") != nullptr;
            if (tracks) includeDisc = context.serverHasDiscNumbers || contentWidth.count("disc");
            if (tracks && filenameFields.empty()) {
                for (const char* key : {"artist", "album", "albumArtist"}) {
                    if (contentWidth.count(key)) continue;
                    for (int i = 0; i < rowCount; ++i) {
                        if (i >= first && i - first < sampleSize) continue;
                        if (cell(i, key).empty()) continue;
                        measureRows(i);
                        break;
                    }
                }
            }
        }
        SelectObject(dc, prior);
        ReleaseDC(list, dc);
        measured = sample;
    }
}

ReportColumns::Order ReportColumns::columnOrder(const ReportContext& context, bool allFields) const {
    Order order;
    if (!context.summaryField.empty()) {
        if (context.summaryField == "album") order.metadata.push_back("year");
        order.metadata.push_back("songCount");
        if (allFields || distinctCounts) order.metadata.push_back("items");
        order.metadata.push_back("duration_seconds");
        return order;
    }

    const bool songs = trackView(context.kind);
    order.albumSequence = context.kind == BrowseKind::albumTracks && !varying.count("album");
    const bool duplicateCredits = !distinctCredits && contentWidth.count("artist") && contentWidth.count("albumArtist");
    auto useful = [&](const std::string& key) {
        if (allFields) return true;
        if (key == "disc") return includeDisc;
        if (!contentWidth.count(key)) return false;
        if (key == "album" && order.albumSequence) return false;
        if (duplicateCredits && key == (songs ? "albumArtist" : "artist")) return false;
        if (key == "details") {
            if (context.kind == BrowseKind::playlists && contentWidth.count("songCount")) return false;
            if ((context.kind == BrowseKind::artists || context.kind == BrowseKind::albumArtists ||
                 context.kind == BrowseKind::genres) && contentWidth.count("albumCount")) return false;
        }
        if (varying.count(key)) return true;
        const auto& value = firstValue.at(key);
        if (((key == "artist" || key == "albumArtist") && value == context.artist) ||
            (key == "genre" && value == context.genre)) return false;
        return std::find(context.groupFields.begin(), context.groupFields.end(), key) == context.groupFields.end();
    };
    auto add = [&](auto& keys, const std::string& key) {
        if (useful(key)) keys.push_back(key);
    };
    if (songs) {
        add(order.identity, allFields || contentWidth.count("artist") ? "artist" : "albumArtist");
        add(order.identity, order.albumSequence ? "track" : "album");
        add(order.identity, "disc");
    } else {
        add(order.identity, "albumArtist");
        add(order.identity, "artist");
    }

    // The sort field explains the current order. Internal IDs, paths, and comments
    // otherwise appear only when the listener explicitly chooses them.
    const std::string sortField = context.sortField == "releaseYear" ? "year" : std::string(context.sortField);
    if (useful(sortField)) order.sortField = sortField;
    if (context.kind == BrowseKind::offline) add(order.metadata, "cache");
    if (context.kind == BrowseKind::playlists) {
        add(order.metadata, "playlistType");
        add(order.metadata, "owner");
    }
    for (const char* key : {"albumCount", "songCount", "duration_seconds", "year", "genre", "details",
                            "albumArtist", "rating_fraction", "playCount", "played",
                            "starred", "updated", "public", "track", "cache", "format",
                            "bit_rate_kbps", "sample_rate_hz", "bits_per_sample", "channels", "created"})
        add(order.metadata, key);
    return order;
}

std::vector<std::string> ReportColumns::defaultPriority(const Columns& fields, const ReportContext& context) const {
    const auto order = columnOrder(context, true);
    std::vector<std::string> keys{fields.front().key};
    for (const auto* group : {&order.identity, &order.metadata})
        for (const auto& key : *group)
            if (findColumn(fields, key) && std::find(keys.begin(), keys.end(), key) == keys.end()) keys.push_back(key);
    for (const auto& field : fields)
        if (std::find(keys.begin(), keys.end(), field.key) == keys.end()) keys.emplace_back(field.key);
    return keys;
}

static std::vector<std::string> settingsFields(const std::vector<std::string>& keys) {
    std::vector<std::string> result;
    for (const auto& key : keys) {
        if (key == filenameTitleField) result.emplace_back("name");
        else if (!isFilenameField(key)) result.push_back(key);
    }
    return result;
}

std::vector<std::string> ReportColumns::visibleSettings() const {
    return settingsFields(visible);
}

std::vector<std::string> ReportColumns::defaultVisible(const Columns& fields, const ReportContext& context) const {
    return headerWidth.empty() ? std::vector<std::string>{fields.front().key} : settingsFields(layout(fields, {}, {}, context).keys);
}

void ReportColumns::fit(HWND list, const Columns& fields, const std::vector<std::string>& configured,
                        const ColumnPolicy& policy, int rowCount, const ReportContext& context, const Cell& cell, const TrackAt& trackAt) {
    if (fields.empty()) return;
    measure(list, fields, rowCount, context, cell, policy.automatic ? trackAt : TrackAt{});
    RECT outer{};
    GetWindowRect(list, &outer);
    // Reserve the scrollbar before the native control updates its scroll range.
    const int width = std::max(0L, outer.right - outer.left - systemMetricForDpi(SM_CXVSCROLL, dpi) - 2);
    // Keep widths set by dragging a native header divider for the life of the table.
    for (int i = 0; i < static_cast<int>(visible.size()); ++i) {
        auto previous = appliedWidth.find(visible[i]);
        const int actual = ListView_GetColumnWidth(list, i);
        if (previous != appliedWidth.end() && previous->second != actual && actual > 0)
            manualWidth[visible[i]] = actual;
    }
    viewportWidth = width;
    auto plan = layout(fields, configured, policy, context);
    if (plan.keys != visible) {
        visible = std::move(plan.keys);
        setListHeader(list, fields, visible);
    }
    for (int i = 0; i < static_cast<int>(visible.size()); ++i) {
        const auto& key = visible[i];
        const int pixels = plan.widths.at(key);
        if (ListView_GetColumnWidth(list, i) != pixels) ListView_SetColumnWidth(list, i, pixels);
        appliedWidth[key] = pixels;
    }
}

ReportColumns::Layout ReportColumns::layout(const Columns& fields, const std::vector<std::string>& configured,
                                            const ColumnPolicy& policy, const ReportContext& context) const {
    const int width = viewportWidth;
    const bool split = policy.automatic && !filenameFields.empty();
    const std::string title = split ? filenameFields.back() : fields.front().key;
    auto preferred = [&](const std::string& key) {
        if (auto custom = manualWidth.find(key); custom != manualWidth.end()) return custom->second;
        auto value = contentWidth.find(key);
        const int fallback = key == title ? MulDiv(140, dpi, 96) : 0;
        return std::max(headerWidth.at(key), value == contentWidth.end() ? fallback : value->second);
    };
    auto contains = [](const auto& keys, const auto& key) {
        return std::find(keys.begin(), keys.end(), key) != keys.end();
    };
    Layout plan;
    auto& next = plan.keys;
    auto& widths = plan.widths;
    if (!policy.automatic) {
        next = configured.empty() ? std::vector<std::string>{title} : configured;
        int others = 0;
        for (const auto& key : next) {
            widths[key] = preferred(key);
            if (key != title) others += widths[key];
        }
        if (contains(next, title) && !manualWidth.count(title)) {
            const int minimum = std::max(headerWidth.at(title), MulDiv(68, dpi, 96));
            widths[title] = std::clamp(width - others, minimum, std::max(minimum, preferred(title)));
        }
    } else {
        int remaining = width;
        std::vector<std::string> flexible;
        auto reserve = [&](const std::string& key, bool compact, bool required = false) {
            if (widths.count(key) || !headerWidth.count(key) || (key != title && contains(policy.hidden, key)) ||
                (!required && !contentWidth.count(key) && !(key == "disc" && includeDisc))) return true;
            if (!required && !distinctCredits && ((key == "albumArtist" && widths.count("artist")) ||
                (key == "artist" && widths.count("albumArtist")))) return true;
            int pixels = preferred(key);
            if (compact && !manualWidth.count(key))
                pixels = std::min(pixels, std::max(headerWidth.at(key), MulDiv(88, dpi, 96)));
            if (!required && pixels > remaining) return false;
            widths[key] = pixels;
            remaining -= pixels;
            if (compact && !manualWidth.count(key)) flexible.push_back(key);
            return true;
        };
        reserve(title, true, true);
        for (const auto& key : filenameFields) reserve(key, true, true);
        for (const auto& key : policy.pinned) if (!split || key != "name") reserve(key, false, true);

        auto order = columnOrder(context);
        if (split && order.sortField == "name") order.sortField.clear();
        if (!policy.priority.empty()) {
            for (const auto& field : fields)
                if (customTagField(field.key) && contentWidth.count(field.key)) order.metadata.push_back(field.key);
            std::vector<std::string> ranked;
            for (const auto& key : policy.priority)
                if (split && key == "name") ranked.push_back(title);
                else if (key == title || contains(order.identity, key) || contains(order.metadata, key)) ranked.push_back(key);
            order.identity.clear();
            order.metadata = std::move(ranked);
        }
        bool fits = true;
        for (const auto& key : order.identity) {
            fits = reserve(key, key != "track" && key != "disc");
            if (!fits) break;
        }
        // Share space between the identifying text columns before admitting more headings.
        auto growText = [&] {
            auto growing = flexible;
            while (remaining > 0 && !growing.empty()) {
                const int share = std::max(1, remaining / static_cast<int>(growing.size()));
                for (auto it = growing.begin(); it != growing.end();) {
                    int& pixels = widths[*it];
                    const int target = preferred(*it);
                    const int extra = std::min({share, remaining, target - pixels});
                    pixels += extra;
                    remaining -= extra;
                    if (pixels == target) it = growing.erase(it);
                    else ++it;
                }
            }
        };
        auto admit = [&](const std::string& key) {
            const bool descriptive = key == "artist" || key == "album" || key == "genre" || key == "albumArtist" || key == "owner" ||
                                     key == "details" || key == "comment" || key == "path" || key == "id" || customTagField(key);
            if (!reserve(key, descriptive)) return false;
            if (descriptive) growText();
            return true;
        };
        if (fits) fits = reserve(order.sortField, true);
        if (policy.priority.empty()) growText();
        if (fits) for (const auto& key : order.metadata) {
            if (key == title) growText();
            else if (!admit(key)) break;
        }
        growText();
        // Admission priority can change with the sort. Keep a heading under the
        // pointer when the listener clicks it a second time to reverse the order.
        auto append = [&](const std::string& key) {
            if (widths.count(key) && !contains(next, key)) next.push_back(key);
        };
        if (split) {
            const auto priority = policy.priority.empty() ? defaultPriority(fields, context) : policy.priority;
            // Three parts have conventional Artist and Album positions. Otherwise
            // keep the anonymous prefix together at the first credit/album position.
            for (const auto& key : priority) {
                if (key == "name") append(title);
                if (filenameFields.size() == 3) {
                    if (key == "artist") append(filenameFields[0]);
                    if (key == "album") append(filenameFields[1]);
                } else if (key == "artist" || key == "album" || key == "albumArtist") {
                    for (size_t i = 0; i + 1 < filenameFields.size(); ++i) append(filenameFields[i]);
                }
                append(key);
            }
            for (const auto& key : filenameFields) append(key);
        }
        if (order.albumSequence && policy.priority.empty()) {
            append("disc");
            append("track");
        }
        if (policy.priority.empty()) append(title);
        for (const auto& key : policy.priority) append(key);
        for (const auto& key : policy.pinned) append(key);
        for (const auto& key : order.identity) append(key);
        for (const auto& key : order.metadata) append(key);
        append(order.sortField);
        append(title);
    }
    return plan;
}
}
