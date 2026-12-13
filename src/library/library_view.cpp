#include "library/library_view.hpp"
#include "catalog/year_tag.hpp"
#include <windows.h>
#include <algorithm>
#include <charconv>
#include <date/date.h>
#include <tuple>

namespace tangerine {
namespace {
const Column title{"name", L"Title", 160}, details{"details", L"Details", 120}, album{"album", L"Album", 150},
    artist{"artist", L"Artist", 125}, albumArtist{"albumArtist", L"Album artist", 125}, genre{"genre", L"Genre", 95},
    year{"year", L"Year", 48}, duration{"duration_seconds", L"Length", 56}, count{"songCount", L"Tracks", 55},
    rating{"rating_fraction", L"Rating", 48}, plays{"playCount", L"Play count", 66}, added{"created", L"Date Added", 135},
    played{"played", L"Last played", 135}, favorite{"starred", L"Favorited", 120}, id{"id", L"ID", 160},
    format{"format", L"Format", 55}, channels{"channels", L"Channels", 62}, bitrate{"bit_rate_kbps", L"Bitrate (kbps)", 80},
    rate{"sample_rate_hz", L"Sample rate (Hz)", 94}, depth{"bits_per_sample", L"Bit depth", 62};

bool albums(BrowseKind kind) {
    return kind == BrowseKind::albums || kind == BrowseKind::genreAlbums || kind == BrowseKind::artistAlbums;
}

std::vector<std::string> decode(const std::string& value, const Columns& allowed, size_t limit = SIZE_MAX, bool acceptCustom = false) {
    std::vector<std::string> keys;
    size_t start = 0;
    while (start < value.size() && keys.size() < limit) {
        auto end = value.find(',', start);
        auto key = value.substr(start, end - start);
        if (customTagField(key)) {
            for (size_t pos = 4; (pos = key.find('%', pos)) != key.npos; ++pos) {
                if (key.compare(pos, 3, "%2C") == 0) key.replace(pos, 3, ",");
                else if (key.compare(pos, 3, "%25") == 0) key.replace(pos, 3, "%");
            }
        }
        if ((findColumn(allowed, key) || (acceptCustom && customTagField(key))) && std::find(keys.begin(), keys.end(), key) == keys.end())
            keys.push_back(std::move(key));
        if (end == value.npos) break;
        start = end + 1;
    }
    return keys;
}
std::string encode(const std::vector<std::string>& keys) {
    std::string result;
    for (const auto& key : keys) {
        if (!result.empty()) result += ',';
        for (char c : key) {
            if (c == ',') result += "%2C";
            else if (c == '%') result += "%25";
            else result += c;
        }
    }
    return result;
}

struct NaturalOrder {
    bool operator()(const std::wstring& left, const std::wstring& right) const {
        return CompareStringEx(LOCALE_NAME_USER_DEFAULT, NORM_IGNORECASE | SORT_DIGITSASNUMBERS,
            left.c_str(), -1, right.c_str(), -1, nullptr, nullptr, 0) == CSTR_LESS_THAN;
    }
};

struct PresetFilter {
    std::string key, cutoff, todayText;
    int year = 0, decade = 0;
    explicit PresetFilter(const std::string& preset) : key(preset) {
        if (key.empty()) return;
        auto today = date::floor<date::days>(std::chrono::system_clock::now());
        year = static_cast<int>(date::year_month_day{today}.year());
        if (key == "created" || key == "played" || key == "updated") {
            cutoff = date::format("%F", today - date::days{30});
            todayText = date::format("%F", today);
        }
        if (key.size() == 4) std::from_chars(key.data(), key.data() + key.size(), decade);
    }
    bool includes(const Track& t) const {
        if (key.empty()) return true;
        if (decade || key == "thisYear") {
            const int first = decade ? decade : year;
            const int last = decade ? first + 9 : first;
            for (const auto& date : yearTagDates(browseField(t, "year"))) {
                int value = 0;
                std::from_chars(date.data(), date.data() + 4, value);
                if (value >= first && value <= last) return true;
            }
            return false;
        }
        if (key == "missing") return t.title.empty() || t.metadata.tags.count("filenameTitle") || t.album.empty() || t.artist.empty();
        if (key == "rock" || key == "classical") return matches(t.genre, key == "rock" ? L"rock" : L"classical");
        if (!cutoff.empty()) {
            auto value = browseField(t, key);
            return value.size() >= 10 && value.compare(0, 10, cutoff) >= 0 && value.compare(0, 10, todayText) <= 0;
        }
        if (key == "rating_fraction") {
            return t.metadata.ratingFraction && *t.metadata.ratingFraction >= 0.8;
        }
        const auto count = browseField(t, "playCount");
        const bool played = (!count.empty() && count != "0") || !browseField(t, "played").empty();
        return key == "unplayed" ? !played : played;
    }
};
}

const std::vector<MusicPreset>& musicPresets(BrowseKind kind) {
    static const std::vector<MusicPreset> music{
        {"thisYear", L"Audio from this year"}, {"plays", L"Most played", "playCount"},
        {"unplayed", L"Never played"}, {"created", L"Recently added (30 days)", "created"},
        {"updated", L"Recently modified (30 days)", "updated"}, {"played", L"Recently played (30 days)", "played"},
        {"rating_fraction", L"Top rated (4 stars and up)", "rating_fraction"},
        {"1960", L"1960s music"}, {"1970", L"1970s music"}, {"1980", L"1980s music"}, {"1990", L"1990s music"},
        {"2000", L"2000s music"}, {"2010", L"2010s music"}, {"2020", L"2020s music"},
        {"classical", L"Classical music"}, {"rock", L"Rock music"}, {"missing", L"Missing title, artist or album"}};
    static const std::vector<MusicPreset> none;
    return trackView(kind) || kind == BrowseKind::albums ? music : none;
}

const Column* findColumn(const Columns& fields, std::string_view key) {
    auto it = std::find_if(fields.begin(), fields.end(), [&](const Column& c) { return c.key == key; });
    return it == fields.end() ? nullptr : &*it;
}

static Columns standardViewFields(BrowseKind kind) {
    if (kind == BrowseKind::radio) return {{"name", L"Station", 180}, {"details", L"Stream host", 150}};
    if (trackView(kind)) return {title, artist, album, duration, {"cache", L"Cache", 84}, albumArtist,
        {"disc", L"Disc", 4}, {"track", L"Track", 6}, genre, year, rating, plays, added, played,
        favorite, format, bitrate, channels, rate, depth, {"bpm", L"BPM", 45}, {"comment", L"Comment", 150},
        {"path", L"Path", 190}, id};
    if (albums(kind)) return {{"name", L"Album", 160}, albumArtist, artist, genre, year, count, duration, plays,
        rating, added, played, favorite, id};
    if (kind == BrowseKind::playlists) return {{"name", L"Playlist", 160}, {"playlistType", L"Type", 68}, details, {"owner", L"Owner", 100},
        count, duration, {"public", L"Public", 52}, {"updated", L"Last updated", 135}, id};
    if (kind == BrowseKind::genres || kind == BrowseKind::artists || kind == BrowseKind::albumArtists)
        return {{"name", kind == BrowseKind::genres ? L"Genre" : kind == BrowseKind::artists ? L"Artist" : L"Album artist", 160},
            details, {"albumCount", L"Albums", 60}, count, id};
    return {{"name", L"Name", 160}, details, artist, albumArtist, genre, year, count, duration, id};
}

static Columns standardFilterFields(BrowseKind kind) {
    if (trackView(kind) || kind == BrowseKind::albums) return {album, albumArtist, artist, genre, year, format,
        rating, channels, bitrate, rate, depth, {"cache", L"Cache", 84}};
    if (albums(kind)) return {albumArtist, artist, genre, year, rating, {"name", L"Album", 160}};
    auto fields = viewFields(kind);
    fields.erase(std::remove_if(fields.begin(), fields.end(), [](const Column& c) {
        return std::string_view(c.key) == "id" || std::string_view(c.key) == "duration_seconds";
    }), fields.end());
    return fields;
}

static Columns withCustomFields(Columns fields, BrowseKind kind, const CustomTagFields& tags) {
    auto append = [&](const std::set<std::string>& names) {
        for (const auto& name : names) fields.push_back({"tag:" + name, wide(name), 120});
    };
    if (trackView(kind)) append(tags.tracks);
    else if (albums(kind)) append(tags.albums);
    else if (kind == BrowseKind::favorites || kind == BrowseKind::directory || kind == BrowseKind::folderIndex) {
        auto names = tags.albums;
        names.insert(tags.tracks.begin(), tags.tracks.end());
        append(names);
    }
    return fields;
}

Columns viewFields(BrowseKind kind, const CustomTagFields& tags) {
    return withCustomFields(standardViewFields(kind), kind, tags);
}

Columns filterFields(BrowseKind kind, const CustomTagFields& tags) {
    // The Albums filtered layout groups tracks, including their track-only tags.
    return withCustomFields(standardFilterFields(kind), kind == BrowseKind::albums ? BrowseKind::tracks : kind, tags);
}

Columns summaryFields(const std::wstring& label) {
    return {{"value", label, 155}, year, count, duration, {"items", L"Items", 55}};
}
std::vector<std::string> defaultSummaryColumns(std::string_view field) {
    return field == "album" ? std::vector<std::string>{"value","year","songCount"} :
                              std::vector<std::string>{"value","songCount"};
}
std::vector<std::string> defaultTrackColumns(BrowseKind kind, ViewMode mode) {
    if (albums(kind) || kind == BrowseKind::albumTracks || kind == BrowseKind::favorites ||
        (trackView(kind) && mode == ViewMode::covers))
        return {"name","disc","track","artist","album","duration_seconds","cache"};
    return {"name","artist","album","duration_seconds","cache"};
}
std::vector<std::string> defaultColumns(BrowseKind kind) {
    if (trackView(kind)) return defaultTrackColumns(kind);
    if (albums(kind)) return {"name","albumArtist","year","songCount"};
    return {"name","details"};
}

CustomTagFields savedCustomTagFields(BrowseKind kind, const SortTags& settings) {
    CustomTagFields fields;
    for (const auto& [setting, value] : settings) {
        const bool tracks = setting == "customTrackColumns" || setting == "trackColumns" ||
            setting == "columnPriority.tracks" || setting == "pinColumns.tracks" || setting == "hideColumns.tracks";
        const bool items = setting == "itemColumns" || setting == "columnPriority.items" ||
            setting == "pinColumns.items" || setting == "hideColumns.items";
        const bool trackFilters = trackView(kind) || kind == BrowseKind::albums;
        if (setting.rfind("columns.tag:", 0) == 0 && setting.size() > 12)
            (trackFilters ? fields.tracks : fields.albums).insert(setting.substr(12));
        const bool filter = setting == "filters";
        if (!tracks && !items && !filter) continue;
        auto& names = tracks || (filter && trackFilters) ? fields.tracks : fields.albums;
        for (const auto& key : decode(value, {}, SIZE_MAX, true)) names.insert(key.substr(4));
    }
    return fields;
}

ViewOptions readViewOptions(BrowseKind kind, const SortTags& values, bool textCatalog, CustomTagFields* savedFields) {
    auto tags = savedCustomTagFields(kind, values);
    ViewOptions o;
    auto get = [&](const std::string& key) {
        auto it = values.find(key);
        return it == values.end() ? std::string{} : it->second;
    };
    auto mode = get("mode");
    if (kind == BrowseKind::radio) o.mode = ViewMode::list;
    else if (mode == "filtered") o.mode = ViewMode::filtered;
    else if (mode == "list" || (mode.empty() && (trackView(kind) || (textCatalog && kind != BrowseKind::albums))))
        o.mode = ViewMode::list;
    o.albumArt = get("albumArt") != "0" && !(mode.empty() && textCatalog && kind == BrowseKind::albums);
    o.albumResults = get("albumResults") == "1";
    o.albumsRight = get("albumsRight") == "1";
    o.filtersRight = get("filtersRight") == "1";
    o.resultArt = get("resultArt") == "1";
    o.coverTitles = get("coverTitles") != "0";
    o.coverDetails = get("coverDetails") == "1";
    o.automaticAlbumLayout = kind == BrowseKind::albums && o.albumArt && o.mode == ViewMode::covers &&
        (get("albumLayout") == "automatic" || (mode.empty() && !values.count("albumLayout")));
    o.previousAlbumLayout = get("previousAlbumLayout");
    o.trackSort = get("trackSort");
    o.previewSort = get("previewSort");
    const auto preset = get("musicPreset");
    for (const auto& entry : musicPresets(kind)) if (preset == entry.key) o.musicPreset = preset;
    auto split = get("split_percentage");
    int percent = 0;
    std::from_chars(split.data(), split.data() + split.size(), percent);
    if (percent >= 15 && percent <= 85) o.splitPercent = percent;
    auto fields = filterFields(kind, tags);
    o.filters = decode(get("filters"), fields, 3);
    if (o.filters.empty()) o.filters.push_back(fields.front().key);
    const auto trackFields = viewFields(BrowseKind::tracks, tags);
    if (values.count("customTrackColumns")) {
        o.trackColumns = decode(get("customTrackColumns"), trackFields);
    } else {
        // Earlier settings also stored the default when an unrelated view option changed.
        o.trackColumns = decode(get("trackColumns"), trackFields);
        if (o.trackColumns == defaultTrackColumns(BrowseKind::tracks)) o.trackColumns.clear();
    }
    if (o.trackColumns.empty()) o.trackColumns = defaultTrackColumns(kind, o.mode);
    const auto itemKind = trackView(kind) ? BrowseKind::albums : kind;
    o.itemColumns = decode(get("itemColumns"), viewFields(itemKind, tags));
    if (o.itemColumns.empty()) o.itemColumns = defaultColumns(itemKind);
    for (const auto& f : fields) {
        auto columns = decode(get(std::string("columns.") + f.key), summaryFields(f.label));
        o.filterColumns[f.key] = columns.empty() ? defaultSummaryColumns(f.key) : std::move(columns);
    }
    auto policy = [&](const std::string& pane, const Columns& available, bool custom) {
        const auto setting = get("autoColumns." + pane);
        o.columnPolicies[pane] = {setting.empty() ? !custom : setting == "1",
            decode(get("pinColumns." + pane), available), decode(get("hideColumns." + pane), available),
            decode(get("columnPriority." + pane), available)};
    };
    policy("tracks", trackFields, values.count("customTrackColumns") || o.trackColumns != defaultTrackColumns(kind, o.mode));
    policy("items", viewFields(itemKind, tags), o.itemColumns != defaultColumns(itemKind));
    for (const auto& f : fields)
        policy(std::string("filter.") + f.key, summaryFields(f.label), o.filterColumns[f.key] != defaultSummaryColumns(f.key));
    if (savedFields) *savedFields = std::move(tags);
    return o;
}
SortTags writeViewOptions(BrowseKind kind, const ViewOptions& o) {
    SortTags tags{{"mode", o.mode == ViewMode::covers ? "covers" : o.mode == ViewMode::list ? "list" : "filtered"},
        {"albumResults", o.albumResults ? "1" : "0"}, {"albumsRight", o.albumsRight ? "1" : "0"},
        {"filtersRight", o.filtersRight ? "1" : "0"}, {"resultArt", o.resultArt ? "1" : "0"},
        {"albumArt", o.albumArt ? "1" : "0"}, {"coverTitles", o.coverTitles ? "1" : "0"}, {"coverDetails", o.coverDetails ? "1" : "0"},
        {"split_percentage", std::to_string(o.splitPercent)}, {"filters", encode(o.filters)}, {"trackSort", o.trackSort},
        {"musicPreset", o.musicPreset}, {"previewSort", o.previewSort}, {"itemColumns", encode(o.itemColumns)}};
    if (o.trackColumns != defaultTrackColumns(kind, o.mode)) tags["customTrackColumns"] = encode(o.trackColumns);
    if (kind == BrowseKind::albums) {
        tags["albumLayout"] = o.automaticAlbumLayout ? "automatic" : "manual";
        if (!o.previousAlbumLayout.empty()) tags["previousAlbumLayout"] = o.previousAlbumLayout;
    }
    for (const auto& [field, columns] : o.filterColumns) tags["columns." + field] = encode(columns);
    for (const auto& [pane, policy] : o.columnPolicies) {
        tags["autoColumns." + pane] = policy.automatic ? "1" : "0";
        if (!policy.hidden.empty()) tags["hideColumns." + pane] = encode(policy.hidden);
        if (!policy.pinned.empty()) tags["pinColumns." + pane] = encode(policy.pinned);
        if (!policy.priority.empty()) tags["columnPriority." + pane] = encode(policy.priority);
    }
    return tags;
}

std::wstring formatCell(std::string_view key, const std::string& value) {
    if (key == "created" && !value.empty()) {
        const auto ticks = catalogTimestamp(value);
        constexpr int64_t unixEpochInFileTime = 116444736000000000;
        if (ticks && *ticks >= -unixEpochInFileTime && *ticks <= INT64_MAX - unixEpochInFileTime) {
            ULARGE_INTEGER windowsTime{};
            windowsTime.QuadPart = *ticks + unixEpochInFileTime;
            FILETIME fileTime{windowsTime.LowPart, windowsTime.HighPart};
            SYSTEMTIME utc{}, local{};
            if (FileTimeToSystemTime(&fileTime, &utc)) {
                // A date-only tag already denotes a calendar day in its own right.
                if (value.size() == 10) local = utc;
                else if (!SystemTimeToTzSpecificLocalTime(nullptr, &utc, &local)) return wide(value);
                wchar_t date[128]{};
                if (GetDateFormatW(LOCALE_USER_DEFAULT, DATE_SHORTDATE, &local, nullptr, date, 128))
                    return date;
            }
        }
    }
    if (key == "rating_fraction" && !value.empty()) {
        double fraction = 0;
        const auto result = std::from_chars(value.data(), value.data() + value.size(), fraction);
        if (result.ec != std::errc{} || result.ptr != value.data() + value.size()) return {};
        // Keep the five-star label readable while retaining full precision for sorting.
        char label[32];
        auto formatted = std::to_chars(label, label + sizeof(label), fraction * 5, std::chars_format::fixed, 2);
        if (formatted.ec != std::errc{}) return {};
        auto end = formatted.ptr;
        while (end > label && end[-1] == '0') --end;
        if (end > label && end[-1] == '.') --end;
        return wide(std::string_view(label, end - label));
    }
    if (key == "duration_seconds" && !value.empty()) {
        std::int64_t n = 0;
        std::from_chars(value.data(), value.data() + value.size(), n);
        return std::to_wstring(n / 60) + (n % 60 < 10 ? L":0" : L":") + std::to_wstring(n % 60);
    }
    if ((key == "public" || key == "starred") && (value == "0" || value == "1"))
        return value == "1" ? L"Yes" : L"No";
    return wide(value);
}
std::wstring summaryCell(const FilterSummary& row, std::string_view key) {
    if (key == "year") return wide(row.year);
    if (key == "songCount") return row.songs < 0 ? L"" : std::to_wstring(row.songs);
    if (key == "items") return std::to_wstring(row.items);
    if (key == "duration_seconds") return row.seconds > 0 ? formatCell(key, std::to_string(row.seconds)) : L"";
    return row.value;
}

ViewProjection projectRows(const BrowsePage& source, bool songs, const ViewOptions& options,
                           const FilterSelection& selection, SortChoice sort, bool descending,
                           std::shared_ptr<const std::vector<size_t>> order, const std::map<Id,std::string>& cache,
                           const Cancelled& cancelled) {
    ViewProjection out;
    // The Name header in a cover grid labels albums.
    const bool albumOrder = songs && options.mode == ViewMode::covers &&
        (std::string_view(sort.key) == "name" || std::string_view(sort.key) == "album");
    if (albumOrder) sort.key = "album";
    out.order = order ? std::move(order) : std::make_shared<std::vector<size_t>>(songs ?
        sortIndices(source.tracks, sort, descending) : sortIndices(source.items, sort, descending));
    const size_t size = songs ? source.tracks.size() : source.items.size();
    PresetFilter preset(options.musicPreset);
    if (options.mode == ViewMode::list) out.matches.reserve(size);
    std::array<std::map<std::wstring, FilterSummary, NaturalOrder>, 3> groups;
    std::array<FilterSummary, 3> totals;
    using AlbumKey = std::tuple<Id, std::string, std::string, std::string>;
    std::map<AlbumKey, size_t> albums;
    for (size_t pos = 0; pos < size; ++pos) {
        if ((pos % 256) == 0 && cancelled()) return {};
        const int row = static_cast<int>(out.order->empty() ? pos : (*out.order)[pos]);
        if (songs && !preset.includes(source.tracks[row])) continue;
        if (options.mode == ViewMode::list) { out.matches.push_back(row); continue; }
        if (options.mode == ViewMode::covers) {
            const auto& t = source.tracks[row];
            // A missing album ID must not merge unrelated artists or two servers' releases.
            AlbumKey key{t.server, t.albumId, t.albumId.empty() ? t.albumArtist.empty() ? t.artist : t.albumArtist : "",
                         t.albumId.empty() ? t.album : ""};
            auto [it, fresh] = albums.emplace(std::move(key), out.albums.size());
            if (fresh) {
                auto album = trackAlbum(t);
                if (album.title.empty()) album.title = "(no album)";
                out.albums.push_back({{std::move(album), {}, t.coverId, 0, 0, t.metadata}, {}});
            }
            auto& group = out.albums[it->second];
            if (!fresh) {
                for (const auto& [name, values] : t.metadata.customTags) {
                    auto& albumValues = group.item.metadata.customTags[name];
                    for (const auto& value : values)
                        if (std::find(albumValues.begin(), albumValues.end(), value) == albumValues.end())
                            albumValues.push_back(value);
                }
            }
            if (group.item.coverId.empty()) group.item.coverId = t.coverId;
            ++group.item.songCount;
            group.item.duration += t.duration;
            group.rows.push_back(row);
            continue;
        }
        auto field = [&](std::string_view key) {
            if (songs && key == "cache") {
                auto it = cache.find(source.tracks[row].key);
                if (it != cache.end()) return it->second;
            }
            return songs ? browseField(source.tracks[row], key) : browseField(source.items[row], key);
        };
        bool match = true;
        for (size_t i = 0; match && i < options.filters.size(); ++i) {
            const auto& key = options.filters[i];
            const auto years = field("year");
            auto countRow = [&](FilterSummary& group) {
                ++group.items;
                const int count = songs ? 1 : source.items[row].songCount;
                group.songs = count < 0 || group.songs < 0 ? -1 : group.songs + count;
                group.seconds += songs ? source.tracks[row].duration : source.items[row].duration;
            };
            countRow(totals[i]);
            match = selection[i].empty();
            auto addValue = [&](std::wstring value) {
                auto [it, fresh] = groups[i].try_emplace(std::move(value));
                auto& group = it->second;
                if (key == "album" || (!songs && key == "name" && source.items[row].target.kind == BrowseKind::albumTracks))
                    group.albumRows.push_back(row);
                if (fresh) { group.value = it->first; group.year = years; }
                else if (years != group.year) group.year.clear();
                countRow(group);
                if (selection[i].count(it->first)) match = true;
            };
            if (key == "year") {
                std::set<std::string> distinct;
                for (const auto& date : yearTagDates(years)) distinct.insert(date.substr(0, 4));
                if (distinct.empty()) addValue(wide(years));
                for (const auto& year : distinct) addValue(wide(year));
            } else if (customTagField(key)) {
                const auto& tags = songs ? source.tracks[row].metadata.customTags : source.items[row].metadata.customTags;
                const auto found = tags.find(std::string_view(key).substr(4));
                if (found == tags.end()) addValue({});
                else {
                    std::set<std::wstring, NaturalOrder> distinct;
                    for (const auto& value : found->second) distinct.insert(wide(value));
                    for (const auto& value : distinct) addValue(value);
                }
            } else addValue(formatCell(key, field(key)));
        }
        if (match) out.matches.push_back(row);
    }
    for (auto& group : out.albums) {
        std::string albumCredit, performer;
        for (int row : group.rows) {
            const auto& track = source.tracks[row];
            if (!track.albumArtist.empty()) {
                albumCredit = track.albumArtist;
                break;
            }
            if (performer.empty()) performer = track.artist;
            else if (!track.artist.empty() && performer != track.artist) performer = "Various Artists";
        }
        group.item.subtitle = albumCredit.empty() ? performer : albumCredit;
        // An album assembled from songs must not inherit the first song's credit.
        group.item.metadata.tags.erase("artist");
        group.item.metadata.tags.erase("albumArtist");
        if (!albumOrder && std::string_view(sort.key) != "sequence")
            std::stable_sort(group.rows.begin(), group.rows.end(), [&](int a, int b) {
                return albumPosition(source.tracks[a]) < albumPosition(source.tracks[b]);
            });
    }
    for (size_t i = 0; i < groups.size(); ++i) {
        auto& list = out.groups[i];
        auto& all = totals[i];
        all.value = L"All (" + std::to_wstring(groups[i].size()) + L")";
        list.push_back(std::move(all));
        for (auto& entry : groups[i]) list.push_back(std::move(entry.second));
    }
    return out;
}
} // namespace tangerine
