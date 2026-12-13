#include "catalog/browse_sort.hpp"
#include "catalog/year_tag.hpp"
#include <windows.h>
#include <date/date.h>
#include <sstream>
#include <optional>
#include <algorithm>
#include <charconv>
#include <random>
#include <numeric>
#include <limits>
#include <tuple>
#include <type_traits>

namespace tangerine {
namespace {
const SortChoice sequence{"sequence", L"Original order"}, name{"name", L"Name"}, id{"id", L"ID"},
    album{"album", L"Album"}, disc{"disc", L"Disc number", true}, artist{"artist", L"Artist"}, albumArtist{"albumArtist", L"Album Artist"},
    duration{"duration_seconds", L"Duration", true, true}, plays{"playCount", L"Most played", true, true},
    randomOrder{"random", L"Random"}, rating{"rating_fraction", L"Rating", true, true},
    added{"created", L"Recently added", false, true}, played{"played", L"Recently played", false, true},
    songs{"songCount", L"Song count", true, true}, starred{"starred", L"Favorited", false, true},
    release{"releaseYear", L"Release year", true, true}, year{"year", L"Year", true, true},
    albums{"albumCount", L"Album count", true, true}, bpm{"bpm", L"BPM", true, true},
    channels{"channels", L"Channels", true}, comment{"comment", L"Comment"}, genre{"genre", L"Genre"},
    owner{"owner", L"Owner"}, visibility{"public", L"Public", true, true},
    updated{"updated", L"Recently updated", false, true}, sortName{"sortName", L"Sort name"};

std::string tag(const SortTags& tags, std::string_view key, const std::string& fallback = {}) {
    const auto it = tags.find(key);
    return it != tags.end() && !it->second.empty() ? it->second : fallback;
}

std::string number(int64_t value, int minimum = 1) {
    return value >= minimum ? std::to_string(value) : std::string{};
}

std::string customTagText(const MediaMetadata& metadata, std::string_view key) {
    const auto it = metadata.customTags.find(key.substr(4));
    if (it == metadata.customTags.end()) return {};
    std::string text;
    for (const auto& value : it->second) {
        if (!text.empty()) text += " / ";
        text += value;
    }
    return text;
}

std::string field(const LibraryItem& item, std::string_view key) {
    if (customTagField(key)) return customTagText(item.metadata, key);
    if (key == "rating_fraction") return item.metadata.ratingFraction ? decimalText(*item.metadata.ratingFraction) : std::string{};
    if (key == "name") return item.target.title;
    if (key == "details") return item.subtitle;
    if (key == "playlistType") return tag(item.metadata.tags, "smartPlaylist") == "1" ? "Smart" : "";
    if (key == "id") return item.target.id;
    if (key == "songCount") return number(item.songCount, 0);
    if (key == "duration_seconds") return number(item.duration);
    if ((key == "artist" || key == "albumArtist") && item.target.kind == BrowseKind::albumTracks)
        return tag(item.metadata.tags, key, item.subtitle);
    if (key == "releaseYear") return tag(item.metadata.tags, key, tag(item.metadata.tags, "year"));
    return tag(item.metadata.tags, key);
}

std::string field(const Track& t, std::string_view key) {
    if (customTagField(key)) return customTagText(t.metadata, key);
    if (key == "rating_fraction") return t.metadata.ratingFraction ? decimalText(*t.metadata.ratingFraction) : std::string{};
    if (key == "name") return t.title.empty() ? t.id : t.title;
    if (key == "id") return t.id;
    if (key == "artist") return t.artist.empty() ? tag(t.metadata.tags, key) : t.artist;
    if (key == "albumArtist") return t.albumArtist.empty() ? tag(t.metadata.tags, key, t.artist) : t.albumArtist;
    if (key == "album") return t.album;
    if (key == "track") return tag(t.metadata.tags, "vinylPosition", number(t.playingTrack()));
    if (key == "disc") return number(t.playingDisc());
    if (key == "format") return t.suffix;
    if (key == "cache") {
        if (t.pinned) return t.bytes ? "Permanent" : "Pin pending";
        if (t.favorite) return t.bytes ? "Favorite" : "Favorite pending";
        return t.bytes ? "Rolling" : "";
    }
    if (key == "genre") return t.genre;
    if (key == "year") return tag(t.metadata.tags, key, number(t.year));
    if (key == "releaseYear") return tag(t.metadata.tags, key, tag(t.metadata.tags, "year", number(t.year)));
    if (key == "duration_seconds") return number(t.duration);
    if (key == "sortName") return tag(t.metadata.tags, key, t.title);
    return tag(t.metadata.tags, key);
}

int collate(const std::wstring& a, const std::wstring& b) {
    return CompareStringEx(LOCALE_NAME_USER_DEFAULT, NORM_IGNORECASE | SORT_DIGITSASNUMBERS,
        a.c_str(), -1, b.c_str(), -1, nullptr, nullptr, 0) - CSTR_EQUAL;
}

std::pair<int, int> trackPosition(const Track& track) {
    if (track.trackNumber <= 0) return {std::numeric_limits<int>::max(), 0};
    const auto label = track.metadata.tags.find("vinylPosition");
    int side = 0;
    if (label != track.metadata.tags.end() && !label->second.empty()) {
        const char letter = label->second.front();
        side = (letter >= 'a' ? letter - 'a' : letter - 'A') + 1;
    }
    return {side, track.playingTrack()};
}

template<class T>
std::vector<size_t> indicesFor(const std::vector<T>& rows, const SortChoice& choice, bool descending,
                               const std::vector<int>* selectedRows = nullptr) {
    const std::string_view key(choice.key);
    const size_t count = selectedRows ? selectedRows->size() : rows.size();
    if (key == "sequence" || count < 2) return {};
    auto rowAt = [&](size_t i) -> const T& { return rows[selectedRows ? (*selectedRows)[i] : i]; };
    struct Entry {
        std::wstring value, title;
        int64_t number;
        double decimal;
    };
    std::vector<size_t> indices(count);
    std::iota(indices.begin(), indices.end(), size_t{0});
    if (key == "random") {
        // A refresh can insert or remove rows while the listener is browsing this shuffle.
        const auto seed = std::to_string(choice.shuffleSeed ? choice.shuffleSeed : std::random_device{}());
        std::vector<size_t> ranks;
        ranks.reserve(count);
        for (size_t i = 0; i < count; ++i) {
            const auto& row = rowAt(i);
            std::string identity;
            if constexpr (std::is_same_v<T, Track>) identity = std::to_string(row.server) + "/" + row.id;
            else identity = std::to_string(row.target.server) + "/" + std::to_string(static_cast<int>(row.target.kind)) + "/" + row.target.id;
            ranks.push_back(std::hash<std::string>{}(identity + "/" + seed));
        }
        std::stable_sort(indices.begin(), indices.end(), [&](size_t a, size_t b) { return ranks[a] < ranks[b]; });
    } else {
        std::vector<Entry> entries;
        entries.reserve(count);
        const bool date = key == "created" || key == "played" || key == "starred" || key == "updated";
        const bool yearTag = key == "year" || key == "releaseYear";
        for (size_t i = 0; i < count; ++i) {
            const auto& row = rowAt(i);
            auto value = field(row, key);
            if constexpr (std::is_same_v<T, Track>) {
                if (key == "disc" && value.empty()) value = "1";
            }
            int64_t n = 0;
            double decimal = 0;
            if (key == "rating_fraction") decimal = row.metadata.ratingFraction.value_or(0);
            else if (key == "bpm") std::from_chars(value.data(), value.data() + value.size(), decimal);
            else if (yearTag) {
                const auto dates = yearTagDates(value);
                value.clear();
                for (const auto& part : dates) { value += part; value += '\x1f'; }
            } else if (choice.numeric) std::from_chars(value.data(), value.data() + value.size(), n);
            if (date) {
                if (auto parsed = catalogTimestamp(value)) n = *parsed;
                else value.clear();
            }
            entries.push_back({wide(value), key == "name" ? L"" : wide(field(row, "name")), n, decimal});
        }
        std::stable_sort(indices.begin(), indices.end(), [&](size_t left, size_t right) {
            const auto& a = entries[left];
            const auto& b = entries[right];
            if (a.value.empty() != b.value.empty()) return b.value.empty();
            if constexpr (std::is_same_v<T, Track>) {
                if (key == "track") {
                    const auto first = trackPosition(rowAt(left)), second = trackPosition(rowAt(right));
                    if (first != second) return descending ? first > second : first < second;
                }
            }
            if (a.decimal != b.decimal) return descending ? a.decimal > b.decimal : a.decimal < b.decimal;
            int order = yearTag ? a.value.compare(b.value) :
                        choice.numeric || date ? (a.number > b.number) - (a.number < b.number)
                                               : collate(a.value, b.value);
            if (order) return descending ? order > 0 : order < 0;
            if constexpr (std::is_same_v<T, Track>) {
                if (key == "album") {
                    // A compilation with an album ID can contain a different artist on every track.
                    auto release = [](const Track& t) {
                        std::string_view credit = t.albumArtist.empty() ? t.artist : t.albumArtist;
                        return std::tuple{t.server, std::string_view(t.albumId), t.albumId.empty() ? credit : std::string_view{}};
                    };
                    const auto leftRelease = release(rowAt(left)), rightRelease = release(rowAt(right));
                    if (leftRelease != rightRelease) return leftRelease < rightRelease;
                }
                if (key == "album" || key == "disc") {
                    const auto leftPosition = albumPosition(rowAt(left)), rightPosition = albumPosition(rowAt(right));
                    if (leftPosition != rightPosition) return leftPosition < rightPosition;
                }
            }
            return collate(a.title, b.title) < 0;
        });
    }
    return indices;
}

template<class T>
std::vector<size_t> sort(std::vector<T>& rows, const SortChoice& choice, bool descending) {
    auto indices = indicesFor(rows, choice, descending);
    if (indices.empty()) return indices;
    std::vector<T> sorted;
    sorted.reserve(rows.size());
    for (auto i : indices) sorted.push_back(std::move(rows[i]));
    rows.swap(sorted);
    return indices;
}
} // namespace

std::string browseField(const Track& row, std::string_view key) { return field(row, key); }
std::string browseField(const LibraryItem& row, std::string_view key) { return field(row, key); }
std::pair<int, std::pair<int, int>> albumPosition(const Track& track) {
    return {std::max(1, track.playingDisc()), trackPosition(track)};
}

std::vector<size_t> sortIndices(const std::vector<Track>& rows, const SortChoice& choice, bool descending,
                                const std::vector<int>* selectedRows) {
    return indicesFor(rows, choice, descending, selectedRows);
}
std::vector<size_t> sortIndices(const std::vector<LibraryItem>& rows, const SortChoice& choice, bool descending) {
    return indicesFor(rows, choice, descending);
}

// Both APIs use UTC when the timestamp omits an offset.
std::optional<int64_t> catalogTimestamp(std::string value) {
    using Ticks = std::chrono::duration<int64_t, std::ratio<1, 10000000>>;
    std::string format = "%F";
    if (value.size() > 10) {
        format += value[10] == ' ' ? " %T" : "T%T";
        if (value.size() > 19 && value[19] == '.') {
            const auto end = value.find_first_not_of("0123456789", 20);
            const auto digits = (end == value.npos ? value.size() : end) - 20;
            if (!digits) return {};
            if (digits > 7) value.erase(27, digits - 7);
        }
        if (value.back() == 'Z') format += 'Z';
        else if (auto zone = value.find_first_of("+-", 11); zone != value.npos) {
            const auto offset = std::string_view(value).substr(zone + 1);
            if (offset.size() != 2 && offset.size() != 4 && offset.size() != 5) return {};
            if (offset.substr(0, 2) > "23" || (offset.size() == 5 && offset[2] != ':') ||
                (offset.size() > 2 && offset.substr(offset.size() - 2) > "59")) return {};
            format += offset.size() == 5 ? "%Ez" : "%z";
        }
    }
    std::istringstream input(value);
    input.imbue(std::locale::classic());
    date::sys_time<Ticks> time;
    if (!(date::from_stream(input, format.c_str(), time)) || input.peek() != std::char_traits<char>::eof())
        return {};
    return time.time_since_epoch().count();
}

const std::vector<SortChoice>& sortChoices(BrowseKind kind) {
    static const std::vector<SortChoice> albumChoices{albumArtist, id, artist, duration, plays, name,
        randomOrder, rating, added, played, songs, starred, release};
    static const std::vector<SortChoice> artistChoices{albums, starred, plays, name, rating, songs};
    static const std::vector<SortChoice> genreChoices{albums, name, songs};
    static const std::vector<SortChoice> playlistChoices{duration, name, owner, visibility, songs, updated};
    static const std::vector<SortChoice> radioChoices{name, {"details", L"Stream host"}};
    static const std::vector<SortChoice> trackChoices{album, albumArtist, artist, bpm, channels, comment,
        duration, starred, genre, name, plays, randomOrder, rating, added, played, updated, release, year,
        {"track", L"Track number", true}, disc, {"format", L"Format"},
        {"bit_rate_kbps", L"Bitrate", true}, {"sample_rate_hz", L"Sample rate", true}, {"bits_per_sample", L"Bit depth", true},
        {"cache", L"Cache"}, {"path", L"Path"}};
    static const std::vector<SortChoice> orderedTracks = [] {
        std::vector<SortChoice> choices{sequence, id, sortName};
        choices.insert(choices.end(), trackChoices.begin(), trackChoices.end());
        return choices;
    }();
    static const std::vector<SortChoice> folderChoices = [] {
        std::vector<SortChoice> choices{id};
        choices.insert(choices.end(), trackChoices.begin(), trackChoices.end());
        return choices;
    }();
    switch (kind) {
    case BrowseKind::genres: return genreChoices;
    case BrowseKind::artists: case BrowseKind::albumArtists: return artistChoices;
    case BrowseKind::playlists: return playlistChoices;
    case BrowseKind::radio: return radioChoices;
    case BrowseKind::folders: case BrowseKind::directory: case BrowseKind::folderIndex: return folderChoices;
    case BrowseKind::albumTracks: case BrowseKind::playlistTracks: return orderedTracks;
    case BrowseKind::song: case BrowseKind::tracks: case BrowseKind::offline: return trackChoices;
    default: return albumChoices;
    }
}

const SortChoice& defaultSort(BrowseKind kind, bool showingTracks) {
    if (kind == BrowseKind::albums && showingTracks) return album;
    if (kind == BrowseKind::albumTracks) return disc;
    return kind == BrowseKind::playlistTracks ? sequence : name;
}
SortChoice savedSort(BrowseKind kind, std::string_view setting, SortChoice fallback) {
    if (setting.empty() || (setting.front() != '+' && setting.front() != '-')) return fallback;
    const auto key = setting.substr(1);
    if (customTagField(key)) return {std::string(key), wide(key.substr(4)), false, setting.front() == '-'};
    for (auto choice : sortChoices(kind)) {
        if (setting.substr(1) == choice.key) {
            choice.descending = setting.front() == '-';
            return choice;
        }
    }
    return fallback;
}
std::vector<size_t> sortRows(std::vector<Track>& rows, const SortChoice& choice, bool descending) {
    return sort(rows, choice, descending);
}
std::vector<size_t> sortRows(std::vector<LibraryItem>& rows, const SortChoice& choice, bool descending) {
    return sort(rows, choice, descending);
}
} // namespace tangerine
