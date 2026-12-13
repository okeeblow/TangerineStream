#include "network/server.hpp"
#include "catalog/year_tag.hpp"
#include "catalog/path_tags.hpp"
#include "network/event_stream.hpp"
#include "tangerine_product.h"

#include <bcrypt.h>
#include <algorithm>
#include <simdjson.h>
#include <uriparser/Uri.h>
#include <cctype>
#include <chrono>
#include <charconv>
#include <climits>
#include <cmath>
#include <cstdlib>
#include <iterator>
#include <map>
#include <mutex>
#include <set>
#include <optional>

namespace tangerine {
namespace {

std::string hex(const unsigned char* data, std::size_t count) {
    constexpr char digits[] = "0123456789abcdef";
    std::string result;
    result.reserve(count * 2);
    for (std::size_t i = 0; i < count; ++i) {
        result += digits[data[i] >> 4];
        result += digits[data[i] & 15];
    }
    return result;
}

// uriparser's string APIs stop at NUL even with an explicit end pointer.
void appendEscaped(std::string& output, std::string_view bytes) {
    while (!bytes.empty()) {
        const auto part = bytes.substr(0, bytes.find('\0'));
        const auto start = output.size();
        if (part.size() > (output.max_size() - start - 1) / 3) throw Error("URL is too long.");
        output.resize(start + 3 * part.size() + 1);
        auto end = uriEscapeExA(part.data(), part.data() + part.size(), output.data() + start,
                                URI_FALSE, URI_FALSE);
        output.resize(static_cast<std::size_t>(end - output.data()));
        if (part.size() == bytes.size()) break;
        output += "%00";
        bytes.remove_prefix(part.size() + 1);
    }
}

struct Address {
    std::wstring host, target;
    INTERNET_PORT port;
    bool secure;
};

Address splitUrl(const std::wstring& url) {
    URL_COMPONENTS parts{};
    parts.dwStructSize = sizeof(parts);
    parts.dwHostNameLength = parts.dwUrlPathLength = parts.dwExtraInfoLength =
        parts.dwUserNameLength = parts.dwPasswordLength = DWORD(-1);
    if (!WinHttpCrackUrl(url.c_str(), 0, 0, &parts) || !parts.dwHostNameLength ||
        parts.dwUserNameLength || parts.dwPasswordLength ||
        (parts.nScheme != INTERNET_SCHEME_HTTP && parts.nScheme != INTERNET_SCHEME_HTTPS))
        throw Error("Enter an HTTP or HTTPS server address.");
    std::wstring target = parts.dwUrlPathLength
        ? std::wstring(parts.lpszUrlPath, parts.dwUrlPathLength) : L"/";
    if (parts.dwExtraInfoLength) target.append(parts.lpszExtraInfo, parts.dwExtraInfoLength);
    return {{parts.lpszHostName, parts.dwHostNameLength}, std::move(target),
            parts.nPort, parts.nScheme == INTERNET_SCHEME_HTTPS};
}

[[noreturn]] void networkError() {
    throw ConnectionError("Server connection failed (Windows error " + std::to_string(GetLastError()) + ").");
}

class SubsonicError : public Error {
public:
    SubsonicError(int code, const std::string& message, bool fromEnvelope = false)
        : Error(message), code(code), fromEnvelope(fromEnvelope) {}
    int code;
    bool fromEnvelope;
};

// Missing optional fields behave like empty collections or strings in both APIs.
struct JsonArray {
    simdjson::simdjson_result<simdjson::dom::array> value;
    using Iterator = simdjson::dom::array::iterator;

    Iterator begin() const { return value.error() ? Iterator{} : value.value_unsafe().begin(); }
    Iterator end() const { return value.error() ? Iterator{} : value.value_unsafe().end(); }
    std::size_t size() const { return value.error() ? 0 : value.value_unsafe().size(); }
};

struct Json {
    simdjson::simdjson_result<simdjson::dom::element> value{simdjson::NO_SUCH_FIELD};

    Json() = default;
    Json(simdjson::dom::element element) : value(std::move(element)) {}

    Json at(std::string_view key) const {
        auto object = value.get_object();
        Json found;
        if (!object.error()) {
            // Keep the last value for a repeated key, as in cached metadata.
            for (auto field : object.value_unsafe())
                if (field.key == key) found = field.value;
        }
        return found;
    }
    Json requiredObject(std::string_view key) const {
        auto field = at(key);
        if (!field.value.is_object()) throw Error("Missing library response object: " + std::string(key));
        return field;
    }
    JsonArray entries() const {
        if (!value.error() && !value.is_null() && !value.is_array()) throw Error("Invalid library response array.");
        return array();
    }
    JsonArray array() const { return {value.get_array()}; }
    std::string string() const {
        auto text = value.get_string();
        return text.error() ? std::string{} : std::string(text.value_unsafe());
    }
    std::optional<double> number() const {
        auto result = value.get_double();
        if (result.error()) return {};
        return result.value_unsafe();
    }
    std::optional<double> numberOrString() const {
        if (auto n = number()) return n;
        const auto text = string();
        double n = 0;
        const auto end = text.data() + text.size();
        const auto parsed = std::from_chars(text.data(), end, n);
        if (parsed.ec != std::errc{} || parsed.ptr != end) return {};
        return n;
    }
    std::optional<bool> boolean() const {
        auto result = value.get_bool();
        if (result.error()) return {};
        return result.value_unsafe();
    }
    int seconds() const {
        auto n = number();
        return n && *n > 0 && *n <= INT_MAX ? static_cast<int>(*n) : 0;
    }
};

// Elements borrow the document's tape. Keep its address stable when returning
// a document or selecting a Subsonic envelope as its root.
struct JsonDocument : Json {
    std::unique_ptr<simdjson::dom::document> storage;
};

JsonDocument parseJson(const std::string& input) {
    JsonDocument document;
    document.storage = std::make_unique<simdjson::dom::document>();
    simdjson::dom::parser parser;
    if (auto error = parser.allocate(input.size(), 64))
        throw Error(simdjson::error_message(error));
    document.value = parser.parse_into_document(*document.storage, input);
    if (document.value.error())
        throw Error(std::string("Invalid JSON: ") + simdjson::error_message(document.value.error()));
    return document;
}

void checkPlaylistRules(const Json& rules) {
    if (!rules.value.is_object() || rules.at("all").value.is_array() == rules.at("any").value.is_array())
        throw Error("Use an array of rules under either \"all\" or \"any\".");
}

std::string finishJson(simdjson::builder::string_builder& builder) {
    std::string result;
    if (auto error = builder.move_to(result)) throw Error(simdjson::error_message(error));
    return result;
}

template<class Fields>
std::string encodeStringFields(const Fields& fields) {
    simdjson::builder::string_builder builder;
    builder.start_object();
    for (auto field = std::begin(fields); field != std::end(fields); ++field) {
        if (field != std::begin(fields)) builder.append_comma();
        builder.append_key_value(std::string_view(field->first), std::string_view(field->second));
    }
    builder.end_object();
    return finishJson(builder);
}

std::string windowsLines(std::string_view text) {
    std::string result;
    result.reserve(text.size());
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '\n' && (i == 0 || text[i - 1] != '\r')) result += '\r';
        result += text[i];
    }
    return result;
}

JsonDocument readJson(Response& response) {
    if (response.status == 408 || (response.status >= 500 && response.status <= 599))
        throw ConnectionError("The server returned HTTP " + std::to_string(response.status) + ".");
    if (response.status != 200)
        throw Error("The server returned HTTP " + std::to_string(response.status) + ".");
    return parseJson(response.text());
}

std::string trackSuffix(const Json& value) {
    auto suffix = value.at("suffix").string();
    if (suffix.empty() || suffix.size() > 12 ||
        suffix.find_first_not_of("0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz") !=
        std::string::npos) return "mp3";
    return suffix;
}

bool usableId(const std::string& id) {
    return !id.empty() && id.size() <= 512 && id.front() != '\x1f' && id.find('\0') == std::string::npos;
}

void readTempo(SortTags& tags, const Json& field) {
    const auto bpm = field.numberOrString();
    if (bpm && *bpm > 0 && std::isfinite(*bpm)) tags["bpm"] = decimalText(*bpm);
}

MediaMetadata mediaMetadata(const Json& node) {
    MediaMetadata metadata;
    auto& tags = metadata.tags;
    auto value = [](const Json& v) -> std::string {
        if (const auto number = v.number()) {
            if (*number >= 0 && *number <= INT_MAX) return std::to_string(static_cast<int>(*number));
        }
        if (const auto flag = v.boolean()) return *flag ? "1" : "0";
        return v.string();
    };
    auto field = [&](const char* key, std::initializer_list<const char*> aliases) {
        for (auto alias : aliases) {
            auto text = value(node.at(alias));
            if (!text.empty()) { tags.emplace(key, std::move(text)); return; }
        }
    };
    field("created", {"importedAt", "created", "createdAt"});
    field("played", {"played", "playDate"});
    field("starred", {"starredAt", "starred"});
    if (tags.count("starred") && tags.at("starred") == "0") tags.erase("starred");
    for (const char* name : {"userRating", "rating"}) {
        const auto& field = node.at(name);
        auto stars = field.numberOrString();
        if (!stars) continue;
        // Both server adapters use zero for unrated and five for the highest rating.
        if (*stars > 0 && *stars <= 5) metadata.ratingFraction = *stars / 5.0;
        break;
    }
    field("libraryId", {"libraryId"});
    field("playCount", {"playCount"});
    field("albumCount", {"albumCount"});
    field("channels", {"channelCount", "channels"});
    field("bit_rate_kbps", {"bitRate"});
    field("sample_rate_hz", {"samplingRate", "sampleRate"});
    field("bits_per_sample", {"bitDepth"});
    field("path", {"path"});
    readTempo(tags, node.at("bpm"));
    field("comment", {"comment"});
    field("owner", {"owner", "ownerName"});
    field("public", {"public"});
    field("updated", {"changed", "updatedAt"});
    field("sortName", {"sortName", "sortTitle", "orderTitle"});
    field("album", {"album"});
    field("artist", {"displayArtist", "artist"});
    field("albumArtist", {"displayAlbumArtist", "albumArtist"});
    field("genre", {"genre"});
    // Prefer the date text the server retained. Native Navidrome can also send a
    // numeric year alongside a full date or mapped multi-value Date/Year tag.
    auto dateText = [&](const Json& field) {
        std::string result = value(field);
        for (Json entry : field.array()) {
            auto part = value(entry);
            if (part.empty()) continue;
            if (!result.empty()) result += " / ";
            result += part;
        }
        return result;
    };
    const auto mapped = node.at("tags");
    if (auto object = mapped.value.get_object(); !object.error()) {
        for (auto field : object.value_unsafe()) {
            if (field.key.empty() || field.key.find('\0') != field.key.npos ||
                field.key == "year" || field.key == "date" || field.key == "track") continue;
            std::vector<std::string> values;
            for (Json entry : Json(field.value).array()) {
                auto text = entry.string();
                if (!text.empty()) values.push_back(std::move(text));
            }
            if (!values.empty()) metadata.customTags.emplace(field.key, std::move(values));
        }
    }
    std::string year, unrecognizedYear;
    for (const Json source : {mapped.at("year"), mapped.at("date"), node.at("year"), node.at("date")}) {
        const auto date = dateText(source);
        if (date.empty() || date == "0" || date == year) continue;
        if (yearTagDates(date).empty()) {
            if (unrecognizedYear.empty()) unrecognizedYear = date;
            continue;
        }
        if (!year.empty()) year += " / ";
        year += date;
    }
    if (year.empty()) year = unrecognizedYear.empty() ? dateText(node.at("maxYear")) : unrecognizedYear;
    if (!year.empty() && year != "0") tags.emplace("year", displayYearTag(year));
    field("releaseYear", {"releaseYear"});
    if (auto it = tags.find("releaseYear"); it != tags.end()) it->second = displayYearTag(it->second);
    if (!tags.count("releaseYear")) {
        auto year = value(node.at("releaseDate").at("year"));
        if (!year.empty()) tags.emplace("releaseYear", year);
    }
    for (const auto& credit : {std::pair{"artist", "artists"}, std::pair{"albumArtist", "albumArtists"}}) {
        if (tags.count(credit.first)) continue;
        std::string names;
        for (Json artist : node.at(credit.second).array()) {
            const auto name = artist.at("name").string();
            if (name.empty()) continue;
            if (!names.empty()) names += ", ";
            names += name;
        }
        if (!names.empty()) tags.emplace(credit.first, std::move(names));
    }
    return metadata;
}

int positiveInteger(std::string_view text) {
    constexpr std::string_view spaces = " \t\r\n";
    const auto start = text.find_first_not_of(spaces);
    if (start == text.npos) return 0;
    text = text.substr(start, text.find_last_not_of(spaces) - start + 1);
    int number = 0;
    const auto end = text.data() + text.size();
    const auto parsed = std::from_chars(text.data(), end, number);
    return parsed.ec == std::errc{} && parsed.ptr == end && number > 0 ? number : 0;
}

struct NumberTag {
    int number = 0;
    int discPrefix = 0;
    std::string vinyl{};
};

NumberTag readNumberTag(const Json& field, bool allowDiscPrefix) {
    if (auto value = field.number()) {
        if (*value < 1 || *value > INT_MAX) return {};
        const auto number = static_cast<int>(*value);
        return *value == number ? NumberTag{number} : NumberTag{};
    }
    const auto storage = field.string();
    std::string_view text = storage;
    if (auto slash = text.find('/'); slash != text.npos) {
        if (!positiveInteger(text.substr(slash + 1))) return {};
        text = text.substr(0, slash);
    }
    int disc = 0;
    if (auto dash = text.find('-'); allowDiscPrefix && dash != text.npos) {
        disc = positiveInteger(text.substr(0, dash));
        if (!disc) return {};
        text.remove_prefix(dash + 1);
    }
    if (allowDiscPrefix) {
        const auto start = text.find_first_not_of(" \t\r\n");
        if (start == text.npos) return {};
        text = text.substr(start, text.find_last_not_of(" \t\r\n") - start + 1);
        const char side = text.front();
        if ((side >= 'A' && side <= 'Z') || (side >= 'a' && side <= 'z')) {
            const auto digits = text.substr(1);
            const auto number = positiveInteger(digits);
            if (number && digits.find_first_not_of("0123456789") == digits.npos)
                return {number, disc, std::string(text)};
            return {};
        }
    }
    const int number = positiveInteger(text);
    return number ? NumberTag{number, disc} : NumberTag{};
}

void readTrackPosition(Track& track, const Json& item) {
    track.discNumber = readNumberTag(item.at("discNumber"), false).number;
    auto position = readNumberTag(item.at("track"), true);
    if (!position.number) position = readNumberTag(item.at("trackNumber"), true);
    // Navidrome can expose the original Track tag alongside its numeric fields.
    if (position.vinyl.empty() && !position.discPrefix) {
        for (Json tag : item.at("tags").at("track").array()) {
            auto mapped = readNumberTag(tag, true);
            if (mapped.number && (!position.number ||
                (mapped.number == position.number && (mapped.discPrefix || !mapped.vinyl.empty())))) {
                position = mapped;
                break;
            }
        }
    }
    track.trackNumber = position.number;
    if (position.discPrefix && position.number >= 101) track.metadata.tags["combinedTrack"] = "1";
    if (!position.vinyl.empty()) track.metadata.tags["vinylPosition"] = std::move(position.vinyl);
    if (!track.discNumber) track.discNumber = position.discPrefix;
}

void appendTrack(std::vector<Track>& result, Id server, const Json& item) {
    auto id = item.at("id").string();
    if (!usableId(id)) throw Error("The server returned a track without a usable ID.");
    Track track;
    track.server = server;
    track.id = std::move(id);
    track.title = item.at("title").string();
    if (blankTitle(track.title)) track.title.clear();
    track.album = item.at("album").string();
    track.suffix = trackSuffix(item);
    track.mime = item.at("contentType").string();
    track.duration = item.at("duration").seconds();
    track.coverId = item.at("coverArt").string();
    track.albumId = item.at("albumId").string();
    track.artistId = item.at("artistId").string();
    track.metadata = mediaMetadata(item);
    track.metadata.missing = item.at("missing").boolean().value_or(false);
    const auto& tags = track.metadata.tags;
    if (auto it = tags.find("artist"); it != tags.end()) track.artist = it->second;
    if (auto it = tags.find("albumArtist"); it != tags.end()) track.albumArtist = it->second;
    track.albumArtistId = item.at("albumArtistId").string();
    const auto& albumArtists = item.at("albumArtists").array();
    if (track.albumArtistId.empty() && albumArtists.size() == 1) {
        const Json first = *albumArtists.begin();
        track.albumArtistId = first.at("id").string();
    }
    track.genre = item.at("genre").string();
    readTrackPosition(track, item);
    if (auto path = track.metadata.tags.find("path"); path != track.metadata.tags.end()) {
        if (blankTitle(track.title)) {
            track.title = filenameStem(path->second);
            if (!track.title.empty()) track.metadata.tags["filenameTitle"] = "1";
        }
        if (!track.discNumber) {
            track.discNumber = folderDiscNumber(path->second);
            if (track.discNumber) track.metadata.tags["folderDisc"] = "1";
        }
    }
    if (auto it = track.metadata.tags.find("year"); it != track.metadata.tags.end()) track.year = firstTagYear(it->second);
    result.push_back(std::move(track));
}

void appendTracks(std::vector<Track>& result, Id server, const Json& items) {
    for (Json item : items.entries()) appendTrack(result, server, item);
}

std::string itemCount(int count, const char* singular, const char* plural) {
    return std::to_string(count) + " " + (count == 1 ? singular : plural);
}

void appendItem(std::vector<LibraryItem>& result, const Json& node, BrowseKind kind, const std::wstring& query) {
    auto name = node.at("name").string();
    if (name.empty()) name = node.at("title").string();
    if (kind == BrowseKind::song && blankTitle(name)) name = filenameStem(node.at("path").string());
    if (kind == BrowseKind::genreAlbums) name = node.at("value").string();
    auto id = kind == BrowseKind::genreAlbums ? name : node.at("id").string();
    if (!usableId(id)) throw Error("The server returned a library entry without a usable ID.");
    if (name.empty()) name = id;
    auto metadata = mediaMetadata(node);
    if (kind == BrowseKind::albumTracks) {
        auto saveValues = [&](const char* tag, const std::set<std::string>& values) {
            if (values.empty()) return;
            std::string array;
            for (const auto& value : values) {
                if (!array.empty()) array += ',';
                array += jsonString(value);
            }
            metadata.tags[tag] = "[" + array + "]";
        };
        std::set<std::string> performers, albumArtists, genres;
        auto collect = [](std::set<std::string>& out, const Json& entries, const char* field) {
            for (Json entry : entries.array()) {
                auto value = entry.at(field).string();
                if (!value.empty()) out.insert(std::move(value));
            }
        };
        collect(albumArtists, node.at("artists"), "id"); // OpenSubsonic AlbumID3 artists are album artists.
        const auto participants = node.at("participants");
        collect(albumArtists, participants.at("albumartist"), "id");
        auto roles = participants.value.get_object();
        if (!roles.error()) for (auto role : roles.value_unsafe()) collect(performers, Json(role.value), "id");
        collect(genres, node.at("genres"), "name");
        saveValues("participantIds", performers);
        saveValues("albumArtistIds", albumArtists);
        saveValues("genreNames", genres);
    }
    auto credit = metadata.tags.find("artist");
    auto artist = credit == metadata.tags.end() ? std::string{} : credit->second;
    if (!matches(name, query) && !matches(artist, query)) return;
    std::string subtitle = std::move(artist);
    switch (kind) {
    case BrowseKind::genreAlbums:
    case BrowseKind::artistAlbums:
        subtitle = itemCount(node.at("albumCount").seconds(), "album", "albums");
        break;
    case BrowseKind::playlistTracks: {
        if (auto visible = node.at("public").boolean())
            metadata.tags["playlistPublic"] = *visible ? "1" : "0";
        const auto rules = node.at("rules");
        const bool smart = rules.value.is_object() || !node.at("validUntil").string().empty();
        if (smart)
            metadata.tags["smartPlaylist"] = "1";
        else if (!rules.value.error() && rules.value.is_null())
            metadata.tags["smartPlaylist"] = "0";
        subtitle = smart ? "Smart playlist" : itemCount(node.at("songCount").seconds(), "track", "tracks");
        break;
    }
    default: break;
    }
    const auto& count = node.at("songCount");
    result.push_back({{kind, std::move(id), std::move(name)}, std::move(subtitle),
                      node.at("coverArt").string(), kind == BrowseKind::song ? 1 :
                      (count.value.is_number() ? count.seconds() : -1),
                      node.at("duration").seconds(), std::move(metadata)});
}

void appendItems(std::vector<LibraryItem>& result, const Json& items, BrowseKind kind,
                 const std::wstring& query = {}) {
    for (Json node : items.entries()) appendItem(result, node, kind, query);
}

struct AudioFormat {
    const char* codec;
    const char* container;
    const char* suffix;
};

constexpr AudioFormat audioFormats[] = {
    {"mp3", "mp3", "mp3"}, {"opus", "ogg", "opus"}, {"aac", "mp4", "m4a"},
    {"aac", "aac", "aac"}, {"vorbis", "ogg", "ogg"}, {"flac", "flac", "flac"},
    {"wav", "wav", "wav"}
};

unsigned choice(const AudioFormat& format) {
    return 2u << (&format - audioFormats);
}

std::string playableSuffix(const InputExtensions& inputs, const AudioFormat& format) {
    if (inputs.count(format.suffix)) return format.suffix;
    if (std::string_view(format.container) == "mp4" && inputs.count("mp4")) return "mp4";
    return {};
}

using Targets = std::vector<const AudioFormat*>;

std::string clientCapabilities(int kbps, const Targets& targets, bool directPlay, bool allowAlac,
                               const std::string& extraContainer) {
    std::string direct, transcode;
    for (const auto* f : targets) {
        const auto codec = jsonString(f->codec), container = jsonString(f->container);
        if (directPlay) {
            if (!direct.empty()) direct += ',';
            auto containers = container;
            if (std::string_view(f->suffix) != f->container) containers += "," + jsonString(f->suffix);
            auto codecs = codec;
            if (allowAlac && std::string_view(f->container) == "mp4") codecs += ",\"alac\"";
            if (std::string_view(f->codec) == "wav") codecs += ",\"pcm\",\"pcm_s16le\",\"pcm_s24le\"";
            direct += "{\"containers\":[" + containers + "],\"audioCodecs\":[" + codecs + "],\"protocols\":[\"http\"]}";
        }
        if (!transcode.empty()) transcode += ',';
        transcode += "{\"container\":" + container + ",\"audioCodec\":" + codec + ",\"protocol\":\"http\"}";
    }
    if (!extraContainer.empty()) {
        if (!direct.empty()) direct += ',';
        direct += "{\"containers\":[" + jsonString(extraContainer) + "],\"protocols\":[\"http\"]}";
    }
    const auto bps = std::to_string(kbps * 1000);
    return "{\"name\":" + jsonString(TS_PRODUCT_NAME) + ",\"platform\":\"WACUP\",\"maxAudioBitrate\":" + bps +
        ",\"maxTranscodingAudioBitrate\":" + bps + ",\"directPlayProfiles\":[" + direct +
        "],\"transcodingProfiles\":[" + transcode + "],\"codecProfiles\":[]}";
}

bool matchesStream(const AudioFormat& f, const Json& details, bool allowAlac, bool direct) {
    const auto container = details.at("container").string();
    if (container != f.container && container != f.suffix) return false;
    const auto codec = details.at("codec").string();
    if (codec == f.codec) return true;
    if (direct && allowAlac && std::string_view(f.container) == "mp4" && codec == "alac") return true;
    return direct && container == "wav" && (codec == "pcm" || codec.find("pcm_") == 0);
}

std::string escapedDecisionToken(const std::string& token) {
    // The extension defines an opaque, already escaped query value. Escape any
    // remaining reserved characters without encoding existing %HH sequences twice.
    std::string escaped;
    std::string_view remaining(token);
    std::size_t search = 0;
    while ((search = remaining.find('%', search)) != remaining.npos) {
        if (remaining.size() - search >= 3 &&
            std::isxdigit(static_cast<unsigned char>(remaining[search + 1])) &&
            std::isxdigit(static_cast<unsigned char>(remaining[search + 2]))) {
            appendEscaped(escaped, remaining.substr(0, search));
            escaped.append(remaining.substr(search, 3));
            remaining.remove_prefix(search + 3);
            search = 0;
        } else ++search;
    }
    appendEscaped(escaped, remaining);
    return escaped;
}

class Subsonic : public ServerApi {
public:
    Subsonic(HttpClient& http, Server server, const HttpClient::SoftwareObserver& observer)
        : http_(http), server_(std::move(server)), softwareObserver_(observer) {}
    MusicLibraries musicLibraries() override {
        MusicLibraries libraries;
        for (const auto& item : browse({BrowseKind::folders, {}, {}}, {}, 0).items) {
            if (!libraries.emplace(item.target.id, item.target.title).second)
                throw Error("The server returned a duplicate music library.");
        }
        return libraries;
    }
    std::vector<std::string> libraryAlbumIds(const std::string& library, int offset) override {
        auto response = api("getAlbumList2", {{"type", "alphabeticalByName"}, {"musicFolderId", library},
            {"size", std::to_string(pageSize)}, {"offset", std::to_string(offset)}});
        std::vector<std::string> ids;
        for (Json album : response.requiredObject("albumList2").at("album").entries()) {
            auto id = album.at("id").string();
            if (!usableId(id)) throw Error("The server returned an album without an ID.");
            ids.push_back(std::move(id));
        }
        return ids;
    }
    void ping() override { api("ping"); }
    SavedPlayQueue savedQueue() override {
        const bool indexed = indexedQueue();
        const auto response = api(indexed ? "getPlayQueueByIndex" : "getPlayQueue");
        const auto queue = response.requiredObject(indexed ? "playQueueByIndex" : "playQueue");
        SavedPlayQueue result;
        appendTracks(result.tracks, server_.id, queue.at("entry"));
        if (result.tracks.empty()) return result;
        const auto index = queue.at("currentIndex").value.get_int64();
        const auto current = queue.at("current").string();
        auto entry = std::find_if(result.tracks.begin(), result.tracks.end(), [&](const Track& t) { return t.id == current; });
        if (indexed && !index.error() && index.value_unsafe() >= 0 && static_cast<size_t>(index.value_unsafe()) < result.tracks.size())
            result.currentIndex = static_cast<int>(index.value_unsafe());
        else result.currentIndex = entry == result.tracks.end() ? 0 : static_cast<int>(entry - result.tracks.begin());
        auto position = queue.at("position").value.get_int64();
        if (!position.error()) result.positionMs = static_cast<int>(std::clamp<int64_t>(position.value_unsafe(), 0, INT_MAX));
        return result;
    }
    void saveQueue(const std::vector<std::string>& ids, int currentIndex, int positionMs) override {
        if ((!ids.empty() && (currentIndex < 0 || static_cast<size_t>(currentIndex) >= ids.size())) ||
            !std::all_of(ids.begin(), ids.end(), usableId)) throw Error("The player queue is not ready to save.");
        const bool indexed = indexedQueue();
        if (!ids.empty() && !indexed && std::find(ids.begin(), ids.begin() + currentIndex, ids[currentIndex]) != ids.begin() + currentIndex)
            throw Error("This server cannot save the playback position on a repeated track.");
        Parameters body{{"position", std::to_string(ids.empty() ? 0 : std::max(0, positionMs))}};
        if (!ids.empty()) {
            if (indexed) body.emplace_back("currentIndex", std::to_string(currentIndex));
            else body.emplace_back("current", ids[currentIndex]);
        }
        for (const auto& id : ids) body.emplace_back("id", id);
        const auto endpoint = indexed ? "savePlayQueueByIndex" : "savePlayQueue";
        if (server_.isNavidrome() || formPostSupport_) {
            api(endpoint, {}, nullptr, queryString(body).substr(1), nullptr, L"Content-Type: application/x-www-form-urlencoded\r\n");
        } else {
            api(endpoint, std::move(body));
        }
    }
    std::vector<RadioStation> radioStations() override {
        auto response = api("getInternetRadioStations");
        std::vector<RadioStation> stations;
        for (Json station : response.requiredObject("internetRadioStations").at("internetRadioStation").entries()) {
            auto url = station.at("streamUrl").string();
            if (url.empty() || std::any_of(url.begin(), url.end(), [](unsigned char c) {
                return c <= 0x20 || c == 0x7f || c == '\\';
            })) continue;
            // Never hand a local filename or a player command to the input plug-ins.
            Address address;
            try { address = splitUrl(wide(url)); } catch (const Error&) { continue; }
            auto name = station.at("name").string();
            if (name.empty()) name = utf8(address.host);
            stations.push_back({std::move(name), std::move(url), std::move(address.host)});
        }
        return stations;
    }
    void setPlaylistPublic(const std::string& id, bool visible) override {
        if (!usableId(id)) throw Error("Select a playlist to change its visibility.");
        api("updatePlaylist", {{"playlistId", id}, {"public", visible ? "true" : "false"}});
    }
    bool hasJukeboxRole() override {
        return api("getUser", {{"username", server_.user}}).requiredObject("user")
            .at("jukeboxRole").boolean().value_or(false);
    }
    bool hasShareRole() override {
        return sharePermissions().sharing;
    }
    ScanProgress scanProgress(ScanCommand command) override {
        const auto user = api("getUser", {{"username", server_.user}});
        const bool admin = user.requiredObject("user").at("adminRole").boolean().value_or(false);
        if (command != ScanCommand::status && !admin)
            throw Error("Only a server administrator can start a library scan.");
        auto reply = command == ScanCommand::status ? api("getScanStatus") :
            api("startScan", {}, nullptr, command == ScanCommand::full ? "fullScan=true" : "fullScan=false",
                nullptr, L"Content-Type: application/x-www-form-urlencoded\r\n");
        auto status = reply.requiredObject("scanStatus");
        auto running = status.at("scanning").boolean();
        if (!running) throw Error("The server did not report whether a scan is running.");
        return {*running, admin, status.at("count").seconds(), status.at("folderCount").seconds(),
            status.at("lastScan").string(), status.at("error").string(), status.at("scanType").string()};
    }
    std::string createSharingLink(const std::string& id) override {
        if (!usableId(id)) throw Error("Select a server item to share.");
        if (!hasShareRole()) throw Error("Sharing links are disabled on this server.");
        const auto response = api("createShare", {}, nullptr, queryString({{"id", id}}).substr(1), nullptr,
                                  L"Content-Type: application/x-www-form-urlencoded\r\n");
        const auto shares = response.requiredObject("shares").at("share").entries();
        if (shares.size() == 1) {
            for (Json share : shares) {
                auto link = share.at("url").string();
                if (link.empty() || link.find_first_of(" \t\r\n\\") != std::string::npos ||
                    link.find('\0') != std::string::npos) break;
                splitUrl(wide(link));
                return link;
            }
        }
        throw Error("The server did not return a sharing link. Check Shares in Navidrome.");
    }
    JukeboxQueue jukeboxQueue() override {
        const auto response = api("jukeboxControl", {{"action", "get"}});
        const auto playlist = response.requiredObject("jukeboxPlaylist");
        JukeboxQueue queue;
        appendTracks(queue.entries, server_.id, playlist.at("entry"));
        const auto index = playlist.at("currentIndex").value.get_int64();
        const auto playing = playlist.at("playing").boolean();
        const auto gain = playlist.at("gain").number();
        if (index.error() || index.value_unsafe() < -1 || index.value_unsafe() > INT_MAX ||
            !playing || !gain || *gain < 0 || *gain > 1)
            throw Error("The server returned an invalid jukebox status.");
        queue.currentIndex = static_cast<int>(index.value_unsafe());
        queue.playing = *playing;
        queue.volumePercent = static_cast<int>(std::lround(*gain * 100));
        queue.positionSeconds = playlist.at("position").seconds();
        return queue;
    }
    void addToJukebox(const std::vector<std::string>& ids) override {
        if (ids.empty()) throw Error("The selection contains no tracks.");
        Parameters params{{"action", "add"}};
        for (const auto& id : ids) params.emplace_back("id", id);
        jukeboxCommand(params);
    }
    void playJukebox(bool play) override { jukeboxCommand({{"action", play ? "start" : "stop"}}); }
    void skipJukebox(int index) override { jukeboxCommand({{"action", "skip"}, {"index", std::to_string(index)}}); }
    void removeFromJukebox(int index) override { jukeboxCommand({{"action", "remove"}, {"index", std::to_string(index)}}); }
    void setJukeboxVolume(int percent) override {
        jukeboxCommand({{"action", "setGain"}, {"gain", decimalText(std::clamp(percent, 0, 100) / 100.0)}});
    }
    std::string querySoftwareType() override {
        // Some adapters expose a public ping. Confirm the account with a library read first.
        std::string type;
        try {
            type = softwareType(api("getMusicFolders"));
        } catch (const SubsonicError& error) {
            if (error.code != 0 && error.code != 70) throw;
            type = softwareType(api("getAlbumList2", {{"type", "alphabeticalByName"}, {"size", "1"}}));
        }
        if (!type.empty()) return type;
        std::string product;
        try {
            type = softwareType(api("ping", {}, nullptr, {}, &product));
        } catch (const SubsonicError& error) {
            if (error.code != 70) throw;
        }
        if (!type.empty()) return type;
        product = product.substr(0, product.find_first_of("/ ("));
        for (auto legacy : {"Subsonic", "Libresonic", "Airsonic", "Madsonic", "Supysonic"})
            if (_stricmp(product.c_str(), legacy) == 0) return legacy;
        return {};
    }
    LibraryStatus libraryStatus(const std::string& previousScan) override {
        LibraryStatus result;
        try {
            auto response = api("getScanStatus");
            const auto status = response.at("scanStatus");
            result.scanning = status.at("scanning").boolean().value_or(false);
            result.scan = status.at("lastScan").string();
        } catch (const SubsonicError& e) {
            if (e.code >= 40 && e.code < 50) throw;
        }
        if (!result.scanning && result.scan.empty()) {
            const auto prior = previousScan.compare(0, 6, "index:") == 0 ? previousScan.substr(6) : "0";
            try {
                auto reply = api("getIndexes", {{"ifModifiedSince", prior}});
                auto modified = reply.at("indexes").at("lastModified").number();
                if (modified && *modified > 0 && *modified < 1.0e15)
                    result.scan = "index:" + std::to_string(static_cast<std::int64_t>(*modified));
                else if (reply.at("indexes").value.error() && prior != "0") result.scan = previousScan;
            } catch (const SubsonicError& e) {
                if (e.code >= 40 && e.code < 50) throw;
            }
        }
        return result;
    }

    BrowsePage changedObject(BrowseKind collection, const std::string& id) override {
        BrowsePage page;
        const bool album = collection == BrowseKind::albums, song = collection == BrowseKind::tracks;
        const bool playlist = collection == BrowseKind::playlists;
        const auto key = song ? "song" : album ? "album" : playlist ? "playlist" : "artist";
        try {
            auto response = api(song ? "getSong" : album ? "getAlbum" : playlist ? "getPlaylist" : "getArtist", {{"id", id}});
            auto item = response.at(key);
            if (item.at("id").string() != id) throw CatalogMismatch("Unexpected object in library update.");
            if (song) appendTrack(page.tracks, server_.id, item);
            else {
                const auto target = album ? BrowseKind::albumTracks : playlist ? BrowseKind::playlistTracks : BrowseKind::artistAlbums;
                appendItem(page.items, item, target, {});
                if (album) {
                    appendTracks(page.relatedTracks, server_.id, item.at("song"));
                    for (auto& track : page.relatedTracks) if (track.albumId.empty()) track.albumId = id;
                }
            }
        } catch (const SubsonicError& e) {
            if (e.code != 70 || !e.fromEnvelope) throw;
        }
        return page;
    }

    BrowsePage browse(const BrowseLocation& location, const std::string& query, int offset) override {
        BrowsePage result;
        auto filter = wide(query);
        switch (location.kind) {
        case BrowseKind::albums:
        case BrowseKind::genreAlbums:
            return albums(location, query, offset);
        case BrowseKind::genres: {
            auto response = api("getGenres");
            appendItems(result.items, response.requiredObject("genres").at("genre"), BrowseKind::genreAlbums, filter);
            break;
        }
        case BrowseKind::albumArtists: {
            auto response = api("getArtists");
            for (Json index : response.requiredObject("artists").at("index").entries())
                appendItems(result.items, index.at("artist"), BrowseKind::artistAlbums, filter);
            break;
        }
        case BrowseKind::artists: {
            auto response = api("search3", {{"query", query}, {"albumCount", "0"}, {"songCount", "0"},
                {"artistCount", std::to_string(pageSize)}, {"artistOffset", std::to_string(offset)}});
            const auto& entries = response.requiredObject("searchResult3").at("artist");
            result.more = entries.array().size() == pageSize;
            appendItems(result.items, entries, BrowseKind::artistAlbums);
            break;
        }
        case BrowseKind::artistAlbums: {
            auto response = api("getArtist", {{"id", location.id}});
            appendItems(result.items, response.requiredObject("artist").at("album"), BrowseKind::albumTracks, filter);
            break;
        }
        case BrowseKind::folders: {
            auto response = api("getMusicFolders");
            const auto& folders = response.requiredObject("musicFolders").at("musicFolder");
            for (Json folder : folders.entries()) {
                // Some servers encode the library ID as a JSON number.
                auto number = folder.at("id").number();
                auto id = number && *number >= 0 && *number <= INT_MAX && *number == static_cast<int>(*number)
                    ? std::to_string(static_cast<int>(*number)) : folder.at("id").string();
                auto name = folder.at("name").string();
                if (!usableId(id)) throw Error("The server returned a folder without a usable ID.");
                if (name.empty()) name = id;
                if (matches(name, filter))
                    result.items.push_back({{BrowseKind::folderIndex, std::move(id), std::move(name)}, {}, {}});
            }
            break;
        }
        case BrowseKind::folderIndex: {
            auto response = api("getIndexes", {{"musicFolderId", location.id}});
            const auto& indexes = response.requiredObject("indexes");
            for (Json index : indexes.at("index").entries())
                appendItems(result.items, index.at("artist"), BrowseKind::directory, filter);
            appendDirectory(result.items, indexes.at("child"), filter);
            appendDirectoryTracks(result.relatedTracks, indexes.at("child"));
            break;
        }
        case BrowseKind::directory: {
            auto response = api("getMusicDirectory", {{"id", location.id}});
            const auto children = response.requiredObject("directory").at("child");
            appendDirectory(result.items, children, filter);
            appendDirectoryTracks(result.relatedTracks, children);
            break;
        }
        case BrowseKind::playlists: {
            auto response = api("getPlaylists");
            appendItems(result.items, response.requiredObject("playlists").at("playlist"), BrowseKind::playlistTracks, filter);
            break;
        }
        case BrowseKind::favorites: {
            auto response = api("getStarred2");
            const auto& starred = response.requiredObject("starred2");
            appendStarred(result.items, starred, filter);
            appendTracks(result.relatedTracks, server_.id, starred.at("song"));
            break;
        }
        case BrowseKind::tracks:
            result.tracks = songs(query, offset);
            result.more = result.tracks.size() == pageSize;
            return result;
        case BrowseKind::albumTracks: {
            auto response = api("getAlbum", {{"id", location.id}});
            appendTracks(result.tracks, server_.id, response.requiredObject("album").at("song"));
            for (auto& track : result.tracks)
                if (track.albumId.empty()) track.albumId = location.id;
            break;
        }
        case BrowseKind::playlistTracks: {
            auto response = api("getPlaylist", {{"id", location.id}});
            appendTracks(result.tracks, server_.id, response.requiredObject("playlist").at("entry"));
            break;
        }
        case BrowseKind::song: {
            auto response = api("getSong", {{"id", location.id}});
            appendTrack(result.tracks, server_.id, response.requiredObject("song"));
            break;
        }
        case BrowseKind::radio: // Live stations aren't part of the music catalog.
        case BrowseKind::offline:
            break;
        }
        if (!filter.empty()) {
            result.tracks.erase(std::remove_if(result.tracks.begin(), result.tracks.end(),
                [&](const Track& track) {
                    return !matches(track.title, filter) && !matches(track.artist, filter) &&
                        !matches(track.album, filter);
                }), result.tracks.end());
        }
        return result;
    }

    std::string cover(const LibraryItem& item, int size) override {
        auto id = item.coverId;
        if (!usableId(id)) {
            auto representative = representativeCover(item.target);
            if (!representative.empty()) id = std::move(representative);
        }
        if (!usableId(id)) return {};
        Response response(http_, url("getCoverArt", {{"id", id}, {"size", std::to_string(size)}}), L"GET", L"");
        if (response.status != 200) return {};
        auto mime = response.header(WINHTTP_QUERY_CONTENT_TYPE);
        if (!mime.empty() && mime.compare(0, 6, "image/") != 0 &&
            mime.compare(0, 24, "application/octet-stream") != 0) return {};
        auto data = response.text(8 * MiB);
        // Navidrome serves its bundled placeholder with HTTP 200 at every requested size.
        if (item.target.kind == BrowseKind::artistAlbums && data.size() == 546 &&
            md5(data) == "fcec14e686ad5159a8ed7c51936116d7") return {};
        return data;
    }

    Lyrics lyrics(const Track& track) override {
        Parameters params{{"id", track.id}};
        Lyrics result;
        bool answered = false;
        bool lookupFailed = false;
        auto structured = [&](bool enhanced) {
            auto parameters = params;
            if (enhanced) parameters.emplace_back("enhanced", "true");
            try {
                auto response = api("getLyricsBySongId", std::move(parameters), &result.structured);
                answered = true;
                return response;
            } catch (const SubsonicError& error) {
                if (error.code != 0 && error.code != 10 && error.code != 70) throw;
                if (error.code == 0 && !enhanced) lookupFailed = true;
                return JsonDocument{};
            }
        };
        auto response = structured(true);
        if (result.structured.empty()) response = structured(false);
        const auto& variants = response.at("lyricsList").at("structuredLyrics").array();
        for (Json variant : variants) {
            auto kind = variant.at("kind").string();
            if (!kind.empty() && kind != "main") continue;
            const auto& lines = variant.at("line").array();
            bool firstLine = true;
            for (Json line : lines) {
                if (!firstLine) result.plain += "\r\n";
                result.plain += line.at("value").string();
                firstLine = false;
            }
            if (result.plain.find_first_not_of("\r\n\t ") != std::string::npos) {
                result.plain = windowsLines(result.plain);
                return result;
            }
            result.plain.clear();
        }
        if (!track.artist.empty() && !track.title.empty()) {
            try {
                result.plain = windowsLines(api("getLyrics", {{"artist", track.artist}, {"title", track.title}})
                    .at("lyrics").at("value").string());
                answered = true;
            } catch (const SubsonicError& error) {
                if (error.code != 0 && error.code != 10 && error.code != 70) throw;
                if (error.code == 0) lookupFailed = true;
            }
        }
        if (result.plain.empty() && (!answered || lookupFailed)) throw Error("Could not verify lyrics on this server.");
        return result;
    }

    virtual std::vector<Track> songs(const std::string& query, int offset) {
        auto response = api("search3", {{"query", query}, {"artistCount", "0"}, {"albumCount", "0"},
            {"songCount", std::to_string(pageSize)}, {"songOffset", std::to_string(offset)}});
        std::vector<Track> result;
        appendTracks(result, server_.id, response.requiredObject("searchResult3").at("song"));
        return result;
    }

    AudioStream stream(const Track& track, const StreamQuality& quality,
                       const InputExtensions& inputs, unsigned excluded) override {
        if (track.metadata.missing) throw Error("This track is missing from the server.");
        const bool preferOriginal = quality.format == "raw";
        const bool direct = !(excluded & originalSource) && acceptsExtension(inputs, track.suffix);
        const int kbps = preferOriginal ? 0 : quality.kbps;
        if (kbps < 0 || kbps > 100000) throw Error("Invalid streaming bitrate in server settings.");
        auto original = [&] { return AudioStream{url("stream", {{"id", track.id}, {"format", "raw"}}), originalSource, {}}; };

        Targets preferred, alternatives;
        for (const auto& f : audioFormats) {
            if ((excluded & choice(f)) || playableSuffix(inputs, f).empty()) continue;
            (quality.format == f.codec ? preferred : alternatives).push_back(&f);
        }
        if (preferOriginal) {
            const auto lossless = std::find_if(alternatives.begin(), alternatives.end(), [](const AudioFormat* f) {
                return std::string_view(f->codec) == "flac";
            });
            if (lossless != alternatives.end()) std::rotate(alternatives.begin(), lossless, lossless + 1);
        }
        const bool directOnly = preferred.empty() && alternatives.empty();
        if (directOnly && !direct) throw Error("No enabled WACUP input can play the remaining stream formats.");
        if (!hasTranscoding()) {
            if (!kbps && direct && (preferOriginal || quality.format == "auto" || directOnly)) return original();
            if (directOnly) throw Error("No enabled WACUP input supports a transcoding target within the selected bitrate.");
            const auto& f = *(preferred.empty() ? alternatives.front() : preferred.front());
            const std::string format = std::string_view(f.codec) == "vorbis" ? "ogg" : f.codec;
            Parameters params{{"id", track.id}, {"format", format}};
            if (kbps) params.emplace_back("maxBitRate", std::to_string(kbps));
            return {url("stream", std::move(params)), choice(f), playableSuffix(inputs, f)};
        }

        Parameters media{{"mediaId", track.id}, {"mediaType", "song"}};
        std::string reason;
        for (const auto* targets : {&preferred, &alternatives}) {
            if (targets->empty() && !(directOnly && targets == &alternatives)) continue;
            const bool allowAlac = targets == &alternatives;
            // A specialist input (e.g. Monkey's Audio) may play originals even
            // though the server has no corresponding transcoding target.
            std::string extraContainer;
            if (direct && allowAlac && (directOnly || std::none_of(std::begin(audioFormats), std::end(audioFormats),
                [&](const AudioFormat& f) { return track.suffix == f.suffix || track.suffix == f.container; })))
                extraContainer = track.suffix;
            bool offerDirect = direct;
            for (;;) {
                JsonDocument reply;
                try {
                    reply = api("getTranscodeDecision", media, nullptr,
                                clientCapabilities(kbps, *targets, offerDirect, allowAlac, offerDirect ? extraContainer : ""));
                } catch (const SubsonicError& error) {
                    // Some servers report an unavailable encoder as a generic API error.
                    if (error.code != 0 || targets != &preferred || alternatives.empty()) throw;
                    break;
                }
                const auto& decision = reply.at("transcodeDecision");
                auto allowed = [&](const char* key) {
                    return decision.at(key).boolean().value_or(false);
                };
                auto withinRate = [&](const Json& details) {
                    return !kbps || details.at("audioBitrate").seconds() <= kbps * 1000;
                };
                const auto& source = decision.at("sourceStream");
                if (offerDirect && allowed("canDirectPlay") && withinRate(source)) {
                    if (!extraContainer.empty() && source.at("container").string() == extraContainer) return original();
                    for (const auto* f : *targets)
                        if (matchesStream(*f, source, allowAlac, true)) return original();
                }
                const auto& output = decision.at("transcodeStream");
                const auto token = decision.at("transcodeParams").string();
                if (allowed("canTranscode") && !token.empty() && output.at("protocol").string() == "http" && withinRate(output)) {
                    for (const auto* f : *targets) {
                        if (matchesStream(*f, output, false, false))
                            return {url("getTranscodeStream", media) + "&transcodeParams=" + escapedDecisionToken(token),
                                    choice(*f), playableSuffix(inputs, *f)};
                    }
                }
                reason = decision.at("errorReason").string();
                if (!offerDirect || !allowed("canDirectPlay") || targets->empty()) break;
                offerDirect = false;
            }
        }
        throw Error(reason.empty() ? "The server could not supply a format playable by the enabled WACUP inputs." : reason.substr(0, 300));
    }

    void submitListens(const std::vector<PendingListen>& listens) override {
        Parameters parameters{{"submission", "true"}};
        for (const auto& listen : listens) {
            parameters.emplace_back("id", listen.remoteTrackId);
            parameters.emplace_back("time", std::to_string(listen.listenedAtMs));
        }
        api("scrobble", std::move(parameters));
    }

protected:
    HttpClient& http_;
    Server server_;

    struct SharePermissions { bool sharing, downloads; };
    SharePermissions sharePermissions() {
        auto reply = api("getUser", {{"username", server_.user}});
        auto user = reply.requiredObject("user");
        return {user.at("shareRole").boolean().value_or(false), user.at("downloadRole").boolean().value_or(false)};
    }

    std::map<std::string,std::string> publicShareLinks() {
        // The public origin may differ from the account's API origin.
        const auto reply = api("getShares");
        std::map<std::string,std::string> links;
        for (Json row : reply.requiredObject("shares").at("share").entries()) {
            auto url = row.at("url").string();
            if (url.empty() || url.find_first_of(" \t\r\n\\") != url.npos || url.find('\0') != url.npos) continue;
            try { splitUrl(wide(url)); } catch (const Error&) { continue; }
            links.emplace(row.at("id").string(), std::move(url));
        }
        return links;
    }

    void rememberSoftware(std::string type) {
        if (type.empty()) return;
        if (!softwareObserver_ || type == server_.softwareType) return;
        try {
            softwareObserver_(server_, type);
            server_.softwareType = std::move(type);
        } catch (const Error&) {
            // A failed icon cache write must not interrupt the library request.
        }
    }

private:
    const HttpClient::SoftwareObserver& softwareObserver_;

    static std::string softwareType(const Json& reply) {
        auto type = reply.at("type").string();
        if (type.size() > 128 || type.find('\0') != std::string::npos) return "unknown";
        if (!type.empty()) return type;
        const auto booksonic = reply.at("booksonic");
        return booksonic.boolean().value_or(false) || booksonic.string() == "true" ? "Booksonic" : "";
    }

    static void appendStarred(std::vector<LibraryItem>& items, const Json& starred,
                              const std::wstring& query) {
        appendItems(items, starred.at("album"), BrowseKind::albumTracks, query);
        appendItems(items, starred.at("artist"), BrowseKind::artistAlbums, query);
        appendItems(items, starred.at("song"), BrowseKind::song, query);
    }

    void appendDirectoryTracks(std::vector<Track>& result, const Json& items) {
        for (Json node : items.entries()) {
            if (!node.at("isDir").boolean().value_or(false)) appendTrack(result, server_.id, node);
        }
    }

    static void appendDirectory(std::vector<LibraryItem>& result, const Json& items,
                                const std::wstring& query) {
        for (Json node : items.entries()) {
            auto id = node.at("id").string();
            auto title = node.at("title").string();
            auto metadata = mediaMetadata(node);
            auto credit = metadata.tags.find("artist");
            auto artist = credit == metadata.tags.end() ? std::string{} : credit->second;
            if (!usableId(id)) throw Error("The server returned a directory entry without a usable ID.");
            auto kind = node.at("isDir").boolean().value_or(false) ? BrowseKind::directory : BrowseKind::song;
            if (kind == BrowseKind::song && blankTitle(title)) title = filenameStem(node.at("path").string());
            if (title.empty()) title = id;
            if (!matches(title, query) && !matches(artist, query)) continue;
            result.push_back({{kind, std::move(id), std::move(title)}, std::move(artist),
                              node.at("coverArt").string(), kind == BrowseKind::song ? 1 : -1,
                              node.at("duration").seconds(), std::move(metadata)});
        }
    }

    BrowsePage albums(const BrowseLocation& location, const std::string& query, int offset) {
        BrowsePage result;
        if (location.kind == BrowseKind::albums && !query.empty()) {
            auto response = api("search3", {{"query", query}, {"artistCount", "0"}, {"songCount", "0"},
                {"albumCount", std::to_string(pageSize)}, {"albumOffset", std::to_string(offset)}});
            const auto& entries = response.requiredObject("searchResult3").at("album");
            result.more = entries.array().size() == pageSize;
            appendItems(result.items, entries, BrowseKind::albumTracks);
        } else {
            Parameters params{{"type", "alphabeticalByName"}, {"size", std::to_string(pageSize)},
                              {"offset", std::to_string(offset)}};
            if (location.kind == BrowseKind::genreAlbums) {
                params.front().second = "byGenre";
                params.emplace_back("genre", location.id);
            }
            auto response = api("getAlbumList2", std::move(params));
            const auto& entries = response.requiredObject("albumList2").at("album");
            result.more = entries.array().size() == pageSize;
            appendItems(result.items, entries, BrowseKind::albumTracks, wide(query));
        }
        return result;
    }

    std::string representativeCover(const BrowseLocation& location) {
        JsonDocument response;
        Json entries;
        switch (location.kind) {
        case BrowseKind::genreAlbums:
            response = api("getAlbumList2", {{"type", "byGenre"}, {"genre", location.id}, {"size", "5"}});
            entries = response.at("albumList2").at("album");
            break;
        case BrowseKind::playlistTracks:
            response = api("getPlaylist", {{"id", location.id}});
            entries = response.at("playlist").at("entry");
            break;
        case BrowseKind::directory:
            response = api("getMusicDirectory", {{"id", location.id}});
            entries = response.at("directory").at("child");
            break;
        case BrowseKind::song:
            return api("getSong", {{"id", location.id}}).at("song").at("coverArt").string();
        case BrowseKind::albumTracks:
            if (!location.id.empty())
                return api("getAlbum", {{"id", location.id}}).at("album").at("coverArt").string();
            return {};
        default:
            return {};
        }
        for (Json entry : entries.array()) {
            auto cover = entry.at("coverArt").string();
            if (usableId(cover)) return cover;
        }
        return {};
    }

    std::string url(const std::string& endpoint, Parameters parameters) {
        auto salt = randomHex();
        parameters.insert(parameters.end(), {{"u", server_.user}, {"s", salt},
            {"t", md5(server_.password + salt)}, {"v", "1.16.1"},
            {"c", "ml_tangerinestream"}, {"f", "json"}});
        return server_.url + "/rest/" + endpoint + ".view" + queryString(parameters);
    }
    bool indexedQueue() {
        if (indexedQueueSupport_) return *indexedQueueSupport_;
        bool supported = false;
        try {
            auto extensions = api("getOpenSubsonicExtensions");
            for (Json item : extensions.at("openSubsonicExtensions").entries()) {
                auto name = item.at("name").string();
                for (Json version : item.at("versions").entries()) {
                    if (version.seconds() != 1) continue;
                    if (name == "indexBasedQueue") supported = true;
                    if (name == "formPost") formPostSupport_ = true;
                }
            }
        } catch (const SubsonicError& error) {
            if (error.code != 0 && error.code != 70) throw;
        }
        indexedQueueSupport_ = supported;
        return supported;
    }
    std::optional<bool> indexedQueueSupport_;
    bool formPostSupport_ = false;
    bool hasTranscoding() {
        using Clock = std::chrono::steady_clock;
        static std::mutex mutex;
        static std::map<std::pair<std::string,std::string>, std::pair<Clock::time_point,bool>> known;
        const auto key = std::make_pair(server_.url, server_.user);
        {
            std::scoped_lock lock(mutex);
            auto it = known.find(key);
            if (it != known.end() && it->second.first > Clock::now()) return it->second.second;
        }
        bool supported = false;
        try {
            auto extensions = api("getOpenSubsonicExtensions");
            for (Json e : extensions.at("openSubsonicExtensions").array())
                if (e.at("name").string() == "transcoding")
                    for (Json version : e.at("versions").array()) supported |= version.seconds() == 1;
        } catch (const SubsonicError& error) {
            if (error.code != 0 && error.code != 70) throw;
        }
        std::scoped_lock lock(mutex);
        known[key] = {Clock::now() + std::chrono::minutes(10), supported};
        return supported;
    }
    void jukeboxCommand(const Parameters& params) {
        // Keep album and playlist selections in one ordered request, including duplicate IDs.
        api("jukeboxControl", {}, nullptr, queryString(params).substr(1), nullptr,
            L"Content-Type: application/x-www-form-urlencoded\r\n").requiredObject("jukeboxStatus");
    }
    JsonDocument api(const std::string& endpoint, Parameters parameters = {}, std::string* original = nullptr,
             const std::string& body = {}, std::string* httpServer = nullptr,
             const wchar_t* contentType = L"Content-Type: application/json\r\n") {
        Response response(http_, url(endpoint, std::move(parameters)), body.empty() ? L"GET" : L"POST",
                          body.empty() ? L"" : contentType, body);
        if (response.status == 404 || response.status == 501)
            throw SubsonicError(70, "The server does not provide this resource.");
        std::string payload;
        if (original && response.status == 200) payload = response.text(2 * MiB);
        auto envelope = payload.empty() ? readJson(response) : parseJson(payload);
        const auto& result = envelope.at("subsonic-response");
        if (result.at("status").string() != "ok") {
            const auto& error = result.at("error");
            auto reason = error.at("message").string();
            throw SubsonicError(error.at("code").seconds(),
                reason.empty() ? "The Subsonic request failed." : reason.substr(0, 300), true);
        }
        if (httpServer) *httpServer = response.header(WINHTTP_QUERY_SERVER);
        if (softwareObserver_ && endpoint != "ping" && endpoint != "getOpenSubsonicExtensions")
            rememberSoftware(softwareType(result));
        if (original) *original = std::move(payload);
        envelope.value = result.value;
        return envelope;
    }
};

// A reverse proxy can allow OpenSubsonic while denying access to the Navidrome web API.
struct NativeApiUnavailable : Error {
    NativeApiUnavailable() : Error("The Navidrome API is unavailable for this account.") {}
};

bool nativeAccessDenied(DWORD status) {
    return status == 401 || status == 403 || status == 404 || status == 405 || status == 501;
}

class Navidrome final : public Subsonic {
public:
    using Subsonic::Subsonic;

    PlayerDirectory playerDirectory(PlayerAdminPage requested) override {
        PlayerDirectory result;
        auto pages = [&](const char* resource, auto accept) {
            std::set<std::string> seen;
            for (int offset = 0;; offset += pageSize) {
                auto page = list(resource,offset,"id",{});
                for (Json item : page.array()) {
                    auto id = item.at("id").string();
                    if (!usableId(id) || !seen.insert(id).second)
                        throw Error("The server list changed. Refresh before editing.");
                    accept(item);
                }
                if (page.array().size() < pageSize) break;
                if (offset > INT_MAX - 2 * pageSize) throw Error("The server list exceeds the supported size.");
            }
        };
        pages("transcoding", [&](const Json& item) { result.profiles.push_back(profileFromRow(item)); });
        if (requested == PlayerAdminPage::players) {
            pages("player", [&](const Json& item) {
                auto player = playerFromRow(item);
                if (admin_ || player.ownerId == userId_) result.players.push_back(std::move(player));
            });
        } else result.editProfiles = canEditProfiles();
        auto byName = [](const auto& a,const auto& b){return std::tie(a.name,a.id)<std::tie(b.name,b.id);};
        std::sort(result.players.begin(),result.players.end(),byName);
        std::sort(result.profiles.begin(),result.profiles.end(),byName);
        return result;
    }

    void savePlayer(const RegisteredPlayer& original,const RegisteredPlayer& edited) override {
        if (edited.name.empty() || edited.maxKbps < 0) throw Error("Enter a player name and a valid maximum bit rate.");
        auto url = adminRecordUrl("player",original.id);
        auto record = checkedPlayer(url,original);
        // Navidrome accepts complete player objects. Carry the current registration details
        // forward, but never copy an API key into an update (omission preserves the key).
        auto body = "{\"name\":"+jsonString(edited.name)+",\"transcodingId\":"+jsonString(edited.profileId)+
            ",\"maxBitRate\":"+std::to_string(edited.maxKbps)+",\"reportRealPath\":"+(edited.realPaths?"true":"false")+
            ",\"scrobbleEnabled\":"+(edited.submitListens?"true":"false");
        for (auto key : {"userId","client","userAgent","ip","lastSeen"})
            if (record.at(key).value.is_string()) body += ","+jsonString(key)+":"+jsonString(record.at(key).string());
        checkPlayerWrite(*nativeRequest(url,L"PUT",body+"}"));
    }
    void removePlayer(const RegisteredPlayer& original) override {
        auto url = adminRecordUrl("player",original.id);
        checkedPlayer(url,original);
        checkPlayerWrite(*nativeRequest(url,L"DELETE"));
    }
    std::string saveTranscoding(const TranscodingProfile& original,const TranscodingProfile& edited) override {
        if (!canEditProfiles()) throw Error("Transcoding profile editing is disabled for this account or server.");
        if (edited.name.empty() || edited.format.empty() || edited.command.empty() || edited.defaultKbps < 0)
            throw Error("Enter a profile name, target format, encoder command, and a valid bit rate.");
        auto url = server_.url + "/api/transcoding";
        if (!original.id.empty()) {
            url = adminRecordUrl("transcoding",original.id);
            checkProfile(url,original);
        }
        auto body = "{\"name\":"+jsonString(edited.name)+",\"targetFormat\":"+jsonString(edited.format)+
            ",\"command\":"+jsonString(edited.command)+",\"defaultBitRate\":"+std::to_string(edited.defaultKbps)+"}";
        auto response = nativeRequest(url,original.id.empty()?L"POST":L"PUT",body);
        checkPlayerWrite(*response);
        if (!original.id.empty()) return original.id;
        auto id = readJson(*response).at("id").string();
        if (!usableId(id)) throw Error("Navidrome did not confirm the new profile. Refresh before trying again.");
        return id;
    }
    void removeTranscoding(const TranscodingProfile& original) override {
        if (!canEditProfiles()) throw Error("Transcoding profile editing is disabled for this account or server.");
        auto url = adminRecordUrl("transcoding",original.id);
        checkProfile(url,original);
        checkPlayerWrite(*nativeRequest(url,L"DELETE"));
    }

    std::vector<ManagedShare> managedShares() override {
        auto permissions = sharePermissions();
        if (!permissions.sharing) throw Error("Sharing links are disabled for this account.");
        auto links = publicShareLinks();
        std::set<std::string> seen;
        std::vector<ManagedShare> result;
        for (int offset = 0;; offset += pageSize) {
            auto page = list("share", offset, "id", {});
            for (Json row : page.array()) {
                ManagedShare share;
                share.id = row.at("id").string();
                if (!usableId(share.id) || !seen.insert(share.id).second) throw Error("The share list changed. Refresh Share Management.");
                share.description = row.at("description").string();
                share.contents = row.at("contents").string();
                share.owner = row.at("username").string();
                share.expiresAt = row.at("expiresAt").string();
                if (share.expiresAt.starts_with("0001-01-01")) share.expiresAt.clear();
                share.updatedAt = row.at("updatedAt").string();
                share.downloadable = row.at("downloadable").boolean().value_or(false);
                share.downloadsEnabled = permissions.downloads;
                if (auto link = links.find(share.id); link != links.end()) share.url = link->second;
                result.push_back(std::move(share));
            }
            if (page.array().size() < pageSize) break;
            if (offset > INT_MAX - 2 * pageSize) throw Error("The share list exceeds the supported size.");
        }
        return result;
    }

    void saveShare(const ManagedShare& share) override {
        auto url = checkedShareUrl(share, true);
        std::string body = "{\"description\":" + jsonString(share.description) +
            ",\"downloadable\":" + (share.downloadable ? "true" : "false");
        if (!share.expiresAt.empty()) body += ",\"expiresAt\":" + jsonString(share.expiresAt);
        body += '}';
        auto response = nativeRequest(url, L"PUT", body);
        if (response->status < 200 || response->status >= 300)
            throw Error("Navidrome could not save this share (HTTP " + std::to_string(response->status) + ").");
    }

    void revokeShare(const ManagedShare& share) override {
        auto response = nativeRequest(checkedShareUrl(share), L"DELETE");
        if (response->status < 200 || response->status >= 300)
            throw Error("Navidrome could not revoke this share (HTTP " + std::to_string(response->status) + ").");
    }

    std::string querySoftwareType() override {
        auto type = Subsonic::querySoftwareType();
        if (type.empty()) login(&type);
        return type;
    }

    std::optional<AlbumIndexPage> albumIndex(int offset) override try {
        AlbumIndexPage page;
        auto nodes = list("album", offset, "importedAt", {}, true, &page.total);
        for (Json node : nodes.array()) {
            auto id = node.at("id").string();
            if (!usableId(id)) throw CatalogMismatch("Navidrome returned an album without an ID.");
            page.albums.emplace_back(std::move(id), node.at("importedAt").string());
        }
        return page;
    } catch (const NativeApiUnavailable&) { return {}; }

    BrowsePage albumSongs(const std::string& id, int offset) override try {
        auto nodes = list("song", offset, "id", {{"album_id", id}});
        BrowsePage page;
        appendTracks(page.tracks, server_.id, nodes);
        if (page.tracks.size() != nodes.array().size() ||
            std::any_of(page.tracks.begin(), page.tracks.end(), [&](const Track& t) { return t.albumId != id; }))
            throw CatalogMismatch("Navidrome returned an incomplete album.");
        page.more = page.tracks.size() == pageSize;
        return page;
    } catch (const NativeApiUnavailable&) { return Subsonic::albumSongs(id, offset); }

    BrowsePage changedObject(BrowseKind collection, const std::string& id) override try {
        const bool song = collection == BrowseKind::tracks, album = collection == BrowseKind::albums;
        const bool playlist = collection == BrowseKind::playlists;
        const char* resource = song ? "song" : album ? "album" : playlist ? "playlist" : "artist";
        Parameters filters{{"id", id}};
        if (collection == BrowseKind::albumArtists) filters.emplace_back("role", "albumartist");
        auto nodes = list(resource, 0, "id", std::move(filters));
        BrowsePage page;
        for (Json node : nodes.array()) {
            if (node.at("id").string() != id) throw CatalogMismatch("Navidrome did not filter by object ID.");
            if (song) appendTrack(page.tracks, server_.id, node);
            else {
                appendItem(page.items, node, album ? BrowseKind::albumTracks :
                    playlist ? BrowseKind::playlistTracks : BrowseKind::artistAlbums, {});
                if (!page.items.empty() && page.items.back().coverId.empty())
                    page.items.back().coverId = (album ? "al-" : playlist ? "pl-" : "ar-") + id;
            }
        }
        return page;
    } catch (const NativeApiUnavailable&) { return Subsonic::changedObject(collection, id); }

    bool listenForChanges(HANDLE stop, const EventReceiver& receive) override try {
        const auto address = splitUrl(wide(server_.url + "/api/events"));
        auto headers = L"Accept: text/event-stream\r\nx-nd-authorization: Bearer " + wide(login()) + L"\r\n";
        return readEventStream(address.host, address.port, address.secure, address.target, headers, stop,
            [&](const std::string& event, const std::string& data) {
                if (event == "serverStart") { receive({}); return; }
                if (event != "refreshResource") return;
                auto json = parseJson(data);
                auto object = json.value.get_object();
                if (object.error()) throw Error("Invalid Navidrome refresh notification.");
                ResourceChanges changes;
                for (auto field : object.value_unsafe()) {
                    const Json ids(field.value);
                    auto& values = changes[std::string(field.key)];
                    if (ids.string() == "*") values.insert("*");
                    for (Json entry : ids.array()) {
                        auto value = entry.string();
                        if (usableId(value)) values.insert(std::move(value));
                    }
                }
                if (!changes.empty()) receive(changes);
            });
    } catch (const NativeApiUnavailable&) { return false; }

    BrowsePage browse(const BrowseLocation& location, const std::string& query, int offset) override try {
        const char* endpoint = nullptr;
        const char* artPrefix = nullptr;
        BrowseKind target;
        Parameters filters;
        switch (location.kind) {
        case BrowseKind::albums:
            endpoint = "album"; target = BrowseKind::albumTracks; artPrefix = "al-"; break;
        case BrowseKind::albumArtists:
        case BrowseKind::artists:
            endpoint = "artist"; target = BrowseKind::artistAlbums; artPrefix = "ar-";
            if (location.kind == BrowseKind::albumArtists) filters.emplace_back("role", "albumartist");
            break;
        case BrowseKind::playlists:
            endpoint = "playlist"; target = BrowseKind::playlistTracks; artPrefix = "pl-"; break;
        default:
            return Subsonic::browse(location, query, offset);
        }
        if (!query.empty()) filters.emplace_back(location.kind == BrowseKind::playlists ? "q" : "name", query);
        auto nodes = list(endpoint, offset, "name", std::move(filters));
        BrowsePage page;
        page.more = nodes.array().size() == pageSize;
        appendItems(page.items, nodes, target);
        for (auto& item : page.items)
            if (item.coverId.empty()) item.coverId = artPrefix + item.target.id;
        return page;
    } catch (const NativeApiUnavailable&) { return Subsonic::browse(location, query, offset); }

    std::vector<Track> songs(const std::string& query, int offset) override try {
        Parameters parameters;
        if (!query.empty()) parameters.emplace_back("title", query);
        auto items = list("song", offset, "title", std::move(parameters));
        std::vector<Track> result;
        appendTracks(result, server_.id, items);
        return result;
    } catch (const NativeApiUnavailable&) { return Subsonic::songs(query, offset); }

    std::vector<ServerPlaylist> editablePlaylists() override {
        std::vector<ServerPlaylist> result;
        std::set<std::string> seen;
        for (int offset = 0;; offset += pageSize) {
            auto page = list("playlist", offset, "id", {});
            for (Json node : page.array()) {
                auto playlist = readPlaylist(node);
                if (!seen.insert(playlist.id).second) throw Error("The server playlist list changed. Try again.");
                if (!canEditPlaylist(node)) continue;
                result.push_back(std::move(playlist));
            }
            if (page.array().size() < pageSize) break;
            if (offset > INT_MAX - 2 * pageSize) throw Error("The playlist list exceeds the supported size.");
        }
        return result;
    }

    OrdinaryPlaylist ordinaryPlaylist(const std::string& id) override {
        auto header = editableHeader(id);
        OrdinaryPlaylist playlist{id, header.at("name").string(), header.at("updatedAt").string(), {}};
        playlist.uploadedImage = header.at("uploadedImage").string();
        auto url = playlistUrl(id) + "/tracks";
        int previous = 0;
        for (int offset = 0;; offset += pageSize) {
            auto response = nativeRequest(url + queryString({{"_start", std::to_string(offset)},
                {"_end", std::to_string(offset + pageSize)}, {"_sort", "id"}, {"_order", "ASC"}}));
            auto page = readJson(*response);
            if (!page.value.is_array()) throw Error("Navidrome did not return playlist entries.");
            for (Json row : page.array()) {
                // These are server positions, not visible row numbers. Access filters may leave gaps.
                auto pos = row.at("id").string();
                auto song = row.at("mediaFileId").string();
                int position = 0;
                auto parsed = std::from_chars(pos.data(), pos.data() + pos.size(), position);
                if (parsed.ec != std::errc{} || parsed.ptr != pos.data() + pos.size() || position <= previous || !usableId(song))
                    throw Error("The playlist order changed. Refresh the editor.");
                previous = position;
                auto title = row.at("title").string();
                if (title.empty()) title = song;
                playlist.entries.push_back({position, std::move(song), std::move(title), row.at("artist").string()});
            }
            if (page.array().size() < pageSize) break;
            if (offset > INT_MAX - 2 * pageSize) throw Error("The playlist exceeds the supported size.");
        }
        return playlist;
    }

    std::string importPlaylist(std::string m3u, const std::string& filenameStem) override {
        if (m3u.starts_with("\xef\xbb\xbf")) m3u.erase(0, 3);
        if (m3u.empty() || m3u.find('\0') != m3u.npos || filenameStem.find_first_of("\r\n") != filenameStem.npos)
            throw Error("Choose a text M3U or M3U8 playlist.");
        auto entries = [](std::string_view file) {
            size_t count = 0;
            while (!file.empty()) {
                auto end = file.find('\n');
                auto line = file.substr(0, end);
                auto first = line.find_first_not_of(" \t\r");
                if (first != line.npos && line[first] != '#') ++count;
                if (end == file.npos) break;
                file.remove_prefix(end + 1);
            }
            return count;
        };
        auto total = entries(m3u);
        if (!total) throw Error("The playlist contains no track paths.");
        // Navidrome retains the last #PLAYLIST title. Supply the filename only as a fallback.
        m3u.insert(0, "#EXTM3U\n#PLAYLIST:" + filenameStem + "\n");
        auto response = nativeRequest(playlistUrl({}), L"POST", m3u, L"audio/x-mpegurl");
        if (response->status != 201) throw Error("Navidrome could not import the playlist (HTTP " + std::to_string(response->status) + ").");
        auto saved = response->text(64 * MiB);
        if (!saved.starts_with("#EXTM3U")) throw Error("Navidrome did not confirm the imported tracks.");
        auto count = entries(saved);
        return "Imported " + std::to_string(count) + " of " + std::to_string(total) +
               (total == 1 ? " track. " : " tracks. ") + "See Playlists on this server.";
    }

    void setPlaylistImage(const std::string& id, const std::string& previous, const std::optional<std::string>& image) override {
        auto header = editableHeader(id);
        if (header.at("uploadedImage").string() != previous)
            throw Error("The playlist artwork changed. Refresh the editor.");
        auto url = playlistUrl(id) + "/image";
        std::unique_ptr<Response> response;
        if (image) {
            if (image->empty()) throw Error("Choose a nonempty image file.");
            const auto boundary = "TangerineStream" + randomHex();
            auto body = "--" + boundary + "\r\nContent-Disposition: form-data; name=\"image\"; filename=\"cover\"\r\n"
                        "Content-Type: application/octet-stream\r\n\r\n" + *image + "\r\n--" + boundary + "--\r\n";
            response = nativeRequest(url, L"POST", body, L"multipart/form-data; boundary=" + wide(boundary));
        } else {
            if (previous.empty()) throw Error("This playlist has no uploaded artwork.");
            response = nativeRequest(url, L"DELETE");
        }
        if (response->status == 403) throw Error("Navidrome does not permit artwork changes for this account.");
        if (readJson(*response).at("status").string() != "ok") throw Error("Navidrome did not confirm the artwork change.");
    }

    std::string editOrdinaryPlaylist(const PlaylistChange& change) override {
        const auto action = change.action;
        if (action == PlaylistEdit::create ? !change.id.empty() : change.id.empty())
            throw Error("Select a server playlist first.");
        auto url = playlistUrl(change.id);
        if (action != PlaylistEdit::create) {
            auto header = editableHeader(change.id);
            if (header.at("updatedAt").string() != change.revision)
                throw Error("The playlist changed on the server. Refresh before editing.");
        }
        const wchar_t* method = L"PUT";
        std::string body, expected = change.id;
        if (action == PlaylistEdit::create || action == PlaylistEdit::rename) {
            if (change.name.find_first_not_of(" \t\r\n") == std::string::npos) throw Error("Enter a playlist name.");
            body = "{\"name\":" + jsonString(change.name) + "}";
            if (action == PlaylistEdit::create) method = L"POST";
        } else if (action == PlaylistEdit::erase) {
            method = L"DELETE";
        } else {
            auto entryUrl = [&](int position, const std::string& song) {
                if (position <= 0 || !usableId(song)) throw Error("Select a playlist entry first.");
                auto entry = url + "/tracks/" + std::to_string(position);
                if (readJson(*nativeRequest(entry)).at("mediaFileId").string() != song)
                    throw Error("The playlist order changed. Refresh before editing.");
                return entry;
            };
            auto source = entryUrl(change.position, change.song);
            expected = std::to_string(change.position);
            if (action == PlaylistEdit::move) {
                entryUrl(change.destination, change.neighbor);
                body = "{\"insert_before\":" + jsonString(std::to_string(change.destination)) + "}";
            } else {
                method = L"DELETE";
                // The remove endpoint takes the row ID as a repeated query parameter.
                source = url + "/tracks" + queryString({{"id", expected}});
            }
            url = std::move(source);
        }
        auto response = nativeRequest(url, method, body);
        if (response->status == 403 || response->status == 409)
            throw Error("Navidrome no longer allows edits to this playlist.");
        // deluan/rest returns an empty object for successful playlist deletion.
        if (action == PlaylistEdit::erase && (response->status == 200 || response->status == 204)) return change.id;
        auto result = readJson(*response).at("id").string();
        if (!usableId(result) || (!expected.empty() && result != expected))
            throw Error("Navidrome did not confirm the edit. Refresh before trying again.");
        return action == PlaylistEdit::create ? result : change.id;
    }

    std::vector<ServerPlaylist> playlistsContaining(const std::string& song) override {
        if (!usableId(song) || song == "." || song == "..") throw Error("Select a server track first.");
        auto url = server_.url + "/api/song/";
        appendEscaped(url, song);
        auto response = nativeRequest(url + "/playlists");
        auto page = readJson(*response);
        if (!page.value.is_array()) throw Error("Navidrome did not return a list of playlists.");
        std::set<std::string> seen;
        std::vector<ServerPlaylist> result;
        for (Json node : page.array()) {
            auto playlist = readPlaylist(node);
            // A track can occur more than once in the same playlist.
            if (seen.insert(playlist.id).second) result.push_back(std::move(playlist));
        }
        return result;
    }

    size_t appendPlaylistTracks(const std::string& playlist, const std::vector<std::string>& songs) override {
        if (!usableId(playlist) || songs.empty() || !std::all_of(songs.begin(), songs.end(), usableId))
            throw Error("Select a server playlist and at least one track.");
        std::string body = "{\"ids\":[";
        for (const auto& song : songs) {
            if (body.back() != '[') body += ',';
            body += jsonString(song);
        }
        body += "]}";
        auto response = nativeRequest(playlistUrl(playlist) + "/tracks", L"POST", body);
        if (response->status == 403) throw Error("This account cannot edit that playlist.");
        auto count = readJson(*response).at("added").value.get_uint64();
        if (count.error() || count.value_unsafe() > songs.size())
            throw Error("Navidrome did not confirm the number added. Check the playlist before trying again.");
        return static_cast<size_t>(count.value_unsafe());
    }

    std::vector<Track> missingTracks() override {
        requireMissingAdmin();
        std::vector<Track> tracks;
        std::set<std::string> seen;
        for (int offset = 0;; offset += pageSize) {
            auto page = list("missing", offset, "id", {});
            for (Json song : page.array()) {
                appendTrack(tracks, server_.id, song);
                if (!tracks.back().metadata.missing || !seen.insert(tracks.back().id).second)
                    throw Error("The missing track list changed. Refresh it and try again.");
            }
            if (page.array().size() < pageSize) return tracks;
            if (offset > INT_MAX - 2 * pageSize) throw Error("The missing track list exceeds the supported size.");
        }
    }

    void clearMissingTracks(const std::vector<std::string>& ids) override {
        if (ids.empty() || !std::all_of(ids.begin(), ids.end(), usableId)) throw Error("Select missing tracks first.");
        requireMissingAdmin();
        // No id parameters means purge the whole server. Send only displayed IDs,
        // including for Clear all, and keep the request line within proxy limits.
        for (size_t i = 0; i < ids.size();) {
            std::string query;
            do {
                query += query.empty() ? "?id=" : "&id=";
                appendEscaped(query, ids[i++]);
            } while (i < ids.size() && query.size() + 4 + ids[i].size() * 3 < 4096);
            auto response = nativeRequest(server_.url + "/api/missing" + query, L"DELETE");
            if (response->status != 200 && response->status != 204)
                throw Error("Could not clear the missing tracks. Refresh the list to check which tracks remain.");
        }
    }

    UserDirectory userDirectory() override {
        requireUserAdmin();
        UserDirectory directory;
        directory.signedIn = userId_;
        std::set<std::string> users;
        for (const auto endpoint : {std::string_view("user"), std::string_view("library")}) {
            for (int offset = 0;; offset += pageSize) {
                const auto page = list(endpoint.data(), offset, "id", {});
                for (Json record : page.array()) {
                    if (endpoint == "user") {
                        auto user = readManagedUser(record);
                        if (!users.insert(user.id).second) throw Error("The user list changed. Refresh it and try again.");
                        directory.users.push_back(std::move(user));
                    } else {
                        const auto id = userLibraryId(record);
                        if (!directory.libraries.emplace(id, record.at("name").string()).second)
                            throw Error("The library list changed. Refresh it and try again.");
                        if (record.at("defaultNewUsers").boolean().value_or(false)) directory.defaultLibraries.insert(id);
                    }
                }
                if (page.array().size() < pageSize) break;
                if (offset > INT_MAX - 2 * pageSize) throw Error("The directory exceeds the supported size.");
            }
        }
        std::sort(directory.users.begin(), directory.users.end(), [](const auto& a, const auto& b) { return a.login < b.login; });
        return directory;
    }

    std::string saveUser(const ManagedUser& user, const std::string& password) override {
        requireUserAdmin();
        if (user.login.empty() || user.name.empty() || (user.id.empty() && password.empty()))
            throw Error("Enter a username, display name, and a password for a new user.");
        auto url = managedUserUrl(user.id);
        auto body = "{\"userName\":" + jsonString(user.login) + ",\"name\":" + jsonString(user.name) +
                    ",\"email\":" + jsonString(user.email) + ",\"isAdmin\":" + (user.admin ? "true" : "false");
        if (!password.empty()) body += ",\"password\":" + jsonString(password);
        if (!user.id.empty()) {
            auto record = currentManagedUser(user);
            if (user.id == userId_ && (!user.admin || user.login != record.at("userName").string() || !password.empty()))
                throw Error("Use another administrator connection to change the signed-in account's login or role.");
            // Navidrome's PUT replaces the whole record. Carry fields not edited here forward,
            // including the user's listen filter and timestamps.
            simdjson::dom::object fields;
            if (record.value.get_object().get(fields)) throw Error("Navidrome did not return the selected user.");
            for (auto field : fields) {
                if (field.key == "userName" || field.key == "name" || field.key == "email" || field.key == "isAdmin" ||
                    field.key == "libraries" || field.key == "password" || field.key == "currentPassword") continue;
                body += "," + jsonString(field.key) + ":" + simdjson::minify(field.value);
            }
        }
        auto response = nativeRequest(url, user.id.empty() ? L"POST" : L"PUT", body + "}");
        checkUserWrite(*response);
        if (!user.id.empty()) return user.id;
        auto id = readJson(*response).at("id").string();
        if (!usableId(id)) throw Error("Navidrome did not confirm the new user. Refresh the list before trying again.");
        return id;
    }

    void setUserLibraries(const ManagedUser& user, const std::set<int>& ids) override {
        requireUserAdmin();
        if (ids.empty()) throw Error("Navidrome requires at least one library for a regular user.");
        auto record = currentManagedUser(user);
        auto current = readManagedUser(record);
        if (current.admin) throw Error("Administrators already have access to every library.");
        if (current.libraries != user.libraries) throw Error("Library access changed. Refresh it before saving.");
        std::string body = "{\"libraryIds\":[";
        for (auto id : ids) {
            if (id <= 0) throw Error("Invalid library ID.");
            if (body.back() != '[') body += ',';
            body += std::to_string(id);
        }
        auto response = nativeRequest(managedUserUrl(user.id) + "/library", L"PUT", body + "]}");
        checkUserWrite(*response);
    }

    void removeUser(const ManagedUser& user) override {
        requireUserAdmin();
        if (user.id == userId_) throw Error("The signed-in administrator cannot be deleted here.");
        currentManagedUser(user);
        auto response = nativeRequest(managedUserUrl(user.id), L"DELETE");
        checkUserWrite(*response);
    }

    SmartPlaylist smartPlaylist(const std::string& id) override {
        auto response = nativeRequest(playlistUrl(id));
        auto playlist = readJson(*response);
        if (playlist.at("id").string() != id) throw Error("Navidrome returned a different playlist.");
        const auto rules = playlist.requiredObject("rules");
        if (!admin_ && (userId_.empty() || playlist.at("ownerId").string() != userId_))
            throw Error("Only the playlist owner or a Navidrome administrator can edit these rules.");
        return {playlist.at("name").string(), windowsLines(simdjson::prettify(rules.value.value_unsafe(), 2)),
                playlist.at("comment").string(), playlist.at("public").boolean().value_or(false),
                playlist.at("sync").boolean().value_or(false)};
    }

    std::string saveSmartPlaylist(const std::string& id, const SmartPlaylist& playlist) override {
        if (playlist.name.find_first_not_of(" \t\r\n") == std::string::npos) throw Error("Enter a playlist name.");
        auto rules = parseJson(playlist.rules);
        checkPlaylistRules(rules);
        const auto body = "{\"name\":" + jsonString(playlist.name) + ",\"comment\":" + jsonString(playlist.comment) +
            ",\"public\":" + (playlist.publicPlaylist ? "true" : "false") +
            ",\"rules\":" + simdjson::minify(rules.value.value_unsafe()) + "}";
        auto response = nativeRequest(playlistUrl(id), id.empty() ? L"POST" : L"PUT", body);
        if (response->status == 403) throw Error("Navidrome denied permission to save this playlist.");
        if (response->status != 200) {
            auto detail = response->text(8192);
            if (detail.size() > 512 || detail.find('<') != std::string::npos) detail.clear();
            throw Error("Navidrome could not save the playlist (HTTP " + std::to_string(response->status) + "). " + detail);
        }
        const auto saved = readJson(*response).at("id").string();
        if (!usableId(saved) || (!id.empty() && saved != id))
            throw Error("Navidrome did not confirm the saved playlist ID. Refresh Playlists to check the result.");
        return saved;
    }

private:
    std::string token_;
    std::string userId_;
    bool admin_ = false;
    static ServerPlaylist readPlaylist(const Json& node) {
        ServerPlaylist playlist{node.at("id").string(), node.at("name").string(), node.at("ownerName").string()};
        if (!usableId(playlist.id)) throw Error("Navidrome returned a playlist without a usable ID.");
        if (playlist.name.empty()) playlist.name = playlist.id;
        return playlist;
    }
    bool canEditPlaylist(const Json& node) const {
        return (admin_ || (!userId_.empty() && node.at("ownerId").string() == userId_)) &&
            !node.at("sync").boolean().value_or(false) && !node.at("rules").value.is_object() &&
            node.at("validUntil").string().empty();
    }
    JsonDocument editableHeader(const std::string& id) {
        if (id.empty()) throw Error("Select a server playlist first.");
        auto header = readJson(*nativeRequest(playlistUrl(id)));
        if (header.at("id").string() != id) throw Error("Navidrome returned a different playlist.");
        if (!canEditPlaylist(header)) throw Error("This playlist is read-only for this account.");
        return header;
    }
    void requireMissingAdmin() {
        if (token_.empty()) token_ = login();
        if (!admin_) throw Error("Only a Navidrome administrator can manage missing tracks.");
    }
    std::string checkedShareUrl(const ManagedShare& share, bool editing = false) {
        if (!usableId(share.id) || share.id == "." || share.id == "..") throw Error("Select a share first.");
        auto permissions = sharePermissions();
        if (!permissions.sharing) throw Error("Sharing links are disabled for this account.");
        auto url = server_.url + "/api/share/";
        appendEscaped(url, share.id);
        auto response = nativeRequest(url);
        auto latest = readJson(*response);
        if (latest.at("id").string() != share.id || latest.at("updatedAt").string() != share.updatedAt)
            throw Error("This share changed. Refresh before editing it.");
        if (editing && !permissions.downloads && share.downloadable != latest.at("downloadable").boolean().value_or(false))
            throw Error("Downloads are disabled on this server.");
        return url;
    }
    std::string adminRecordUrl(const char* resource,const std::string& id) const {
        if (!usableId(id) || id == "." || id == "..") throw Error("Select a server record first.");
        auto url = server_.url + "/api/" + resource + "/";
        appendEscaped(url,id);
        return url;
    }
    static int bitRate(const Json& item,const char* key) {
        const auto n = item.at(key).value.get_int64();
        if (n.error() || n.value_unsafe()<0 || n.value_unsafe()>INT_MAX) throw Error("Invalid server bit rate.");
        return static_cast<int>(n.value_unsafe());
    }
    static RegisteredPlayer playerFromRow(const Json& item) {
        return {item.at("id").string(),item.at("name").string(),item.at("userId").string(),item.at("userName").string(),
            item.at("client").string(),item.at("transcodingId").string(),bitRate(item,"maxBitRate"),
            item.at("scrobbleEnabled").boolean().value_or(false),item.at("reportRealPath").boolean().value_or(false),
            item.at("hasApiKey").boolean().value_or(false)};
    }
    static TranscodingProfile profileFromRow(const Json& item) {
        return {item.at("id").string(),item.at("name").string(),item.at("targetFormat").string(),
                item.at("command").string(),bitRate(item,"defaultBitRate")};
    }
    JsonDocument checkedPlayer(const std::string& url,const RegisteredPlayer& original) {
        auto response = nativeRequest(url);
        auto record = readJson(*response);
        const auto current = playerFromRow(record);
        if (!admin_ && (userId_.empty() || current.ownerId != userId_)) throw Error("This player belongs to another user.");
        auto settings = [](const auto& p) {
            return std::tie(p.id,p.ownerId,p.name,p.profileId,p.maxKbps,p.realPaths,p.submitListens,p.hasApiKey);
        };
        if (settings(current) != settings(original)) throw Error("The player changed. Refresh before editing.");
        return record;
    }
    void checkProfile(const std::string& url,const TranscodingProfile& original) {
        auto response = nativeRequest(url);
        auto current = profileFromRow(readJson(*response));
        auto settings = [](const auto& p) {return std::tie(p.id,p.name,p.format,p.command,p.defaultKbps);};
        if (settings(current) != settings(original)) throw Error("The transcoding profile changed. Refresh before editing.");
    }
    bool canEditProfiles() {
        if (token_.empty()) token_ = login();
        if (!admin_) return false;
        // Navidrome removes the POST route when EnableTranscodingConfig is off. A reverse
        // proxy may suppress Allow; in that case the write's own status is authoritative.
        auto methods = nativeRequest(server_.url+"/api/transcoding",L"OPTIONS");
        if (methods->status == 401 || methods->status == 403) return false;
        return methods->allowsMethod("POST").value_or(true);
    }
    static void checkPlayerWrite(const Response& response) {
        if (response.status == 401 || response.status == 403) throw Error("Navidrome denied permission to change this record.");
        if (response.status == 405) throw Error("Editing is disabled on this server.");
        if (response.status == 404) throw Error("This server record no longer exists.");
        if (response.status < 200 || response.status >= 300)
            throw Error("Navidrome rejected the change (HTTP "+std::to_string(response.status)+"). Refresh to check the result.");
    }
    std::chrono::steady_clock::time_point retryLoginAfter_{};

    std::string playlistUrl(const std::string& id) const {
        auto url = server_.url + "/api/playlist";
        if (!id.empty()) {
            if (!usableId(id) || id == "." || id == "..") throw Error("Invalid playlist ID.");
            url += '/';
            appendEscaped(url, id);
        }
        return url;
    }

    void requireUserAdmin() {
        if (token_.empty()) token_ = login();
        if (!admin_ || userId_.empty()) throw Error("Only a Navidrome administrator can manage users and library access.");
    }
    static int userLibraryId(const Json& record) {
        const auto id = record.at("id").value.get_int64();
        if (id.error() || id.value_unsafe() <= 0 || id.value_unsafe() > INT_MAX) throw Error("Invalid library ID.");
        return static_cast<int>(id.value_unsafe());
    }
    static ManagedUser readManagedUser(const Json& record) {
        ManagedUser user;
        user.id = record.at("id").string();
        user.login = record.at("userName").string();
        user.name = record.at("name").string();
        user.email = record.at("email").string();
        user.updated = record.at("updatedAt").string();
        auto admin = record.at("isAdmin").boolean();
        if (!usableId(user.id) || user.login.empty() || !admin) throw Error("Navidrome returned an incomplete user.");
        user.admin = *admin;
        for (Json library : record.at("libraries").entries()) user.libraries.insert(userLibraryId(library));
        return user;
    }
    std::string managedUserUrl(const std::string& id) const {
        auto url = server_.url + "/api/user";
        if (!id.empty()) {
            if (!usableId(id) || id == "." || id == "..") throw Error("Invalid user ID.");
            url += '/';
            appendEscaped(url, id);
        }
        return url;
    }
    JsonDocument currentManagedUser(const ManagedUser& user) {
        if (user.id.empty()) throw Error("Select a server user first.");
        auto response = nativeRequest(managedUserUrl(user.id));
        auto record = readJson(*response);
        if (record.at("id").string() != user.id || record.at("updatedAt").string() != user.updated)
            throw Error("The server user changed. Refresh the list before saving.");
        return record;
    }
    static void checkUserWrite(const Response& response) {
        if (response.status == 403) throw Error("Navidrome denied permission to manage this user.");
        if (response.status == 404) throw Error("This user or library no longer exists.");
        if (response.status == 422 || response.status == 409)
            throw Error("Navidrome rejected the change. Check the username and account details.");
        if (response.status < 200 || response.status >= 300) throw Error("Navidrome could not complete the user change.");
    }

    JsonDocument list(const char* endpoint, int offset, const char* order, Parameters parameters,
                      bool descending = false, int* total = nullptr) {
        parameters.insert(parameters.end(), {{"_start", std::to_string(offset)},
            {"_end", std::to_string(offset + pageSize)}, {"_sort", order}, {"_order", descending ? "DESC" : "ASC"}});
        auto url = server_.url + "/api/" + endpoint + queryString(parameters);
        auto response = nativeRequest(url);
        if (nativeAccessDenied(response->status)) throw NativeApiUnavailable();
        if (total) {
            auto count = response->header(L"x-total-count");
            int value = -1;
            auto parsed = std::from_chars(count.data(), count.data() + count.size(), value);
            if (parsed.ec == std::errc{} && parsed.ptr == count.data() + count.size() && value >= 0) *total = value;
        }
        auto items = readJson(*response);
        if (!items.value.is_array())
            throw Error("Navidrome returned an unexpected library response.");
        return items;
    }

    static bool validToken(const std::string& token) {
        return !token.empty() && token.find_first_not_of(
            "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_.") == std::string::npos;
    }
    std::unique_ptr<Response> nativeRequest(const std::string& url, const wchar_t* method = L"GET",
                                            const std::string& body = {}, const std::wstring& contentType = L"application/json") {
        auto send = [&] {
            if (token_.empty()) token_ = login();
            auto headers = L"x-nd-authorization: Bearer " + wide(token_) + L"\r\n";
            if (!body.empty()) headers += L"Content-Type: " + contentType + L"\r\n";
            return std::make_unique<Response>(http_, url, method, headers, body);
        };
        auto response = send();
        if (response->status == 401) {
            token_.clear();
            response = send();
        }
        auto renewed = response->header(L"x-nd-authorization");
        if (validToken(renewed)) token_ = std::move(renewed);
        return response;
    }
    std::string login(std::string* software = nullptr) {
        if (std::chrono::steady_clock::now() < retryLoginAfter_) throw NativeApiUnavailable();
        Response response(http_, server_.url + "/auth/login", L"POST",
                          L"Content-Type: application/json\r\n", navidromeLoginBody(server_.user, server_.password));
        if (software && (response.status == 404 || response.status == 405 || response.status == 501))
            return {}; // The authenticated Subsonic server has no native login endpoint.
        if (nativeAccessDenied(response.status)) {
            retryLoginAfter_ = std::chrono::steady_clock::now() + metadataRecheckInterval;
            throw NativeApiUnavailable();
        }
        auto account = readJson(response);
        auto token = account.at("token").string();
        if (!validToken(token))
            throw Error("Navidrome login returned an invalid token.");
        userId_ = account.at("id").string();
        admin_ = account.at("isAdmin").boolean().value_or(false);
        if (!account.at("subsonicSalt").string().empty() && !account.at("subsonicToken").string().empty()) {
            rememberSoftware("navidrome");
            if (software) *software = "navidrome";
        }
        return token;
    }
};

} // namespace

SmartPlaylist parseSmartPlaylistFile(std::string contents, const std::string& filenameStem) {
    // Navidrome's .nsp reader accepts line and block comments outside JSON strings.
    bool quoted = false;
    for (size_t i = 0; i < contents.size(); ++i) {
        if (quoted && contents[i] == '\\') { ++i; continue; }
        if (contents[i] == '"') quoted = !quoted;
        if (quoted || contents[i] != '/' || i + 1 == contents.size()) continue;
        size_t end;
        if (contents[i + 1] == '/') {
            end = contents.find_first_of("\r\n", i + 2);
            if (end == std::string::npos) end = contents.size();
        } else if (contents[i + 1] == '*') {
            end = contents.find("*/", i + 2);
            if (end == std::string::npos) throw Error("Unclosed comment in the smart playlist file.");
            end += 2;
        } else continue;
        std::fill(contents.begin() + i, contents.begin() + end, ' ');
        i = end - 1;
    }
    auto file = parseJson(contents);
    checkPlaylistRules(file);
    SmartPlaylist playlist;
    playlist.name = file.at("name").string();
    if (playlist.name.empty()) playlist.name = filenameStem;
    playlist.comment = file.at("comment").string();
    playlist.publicPlaylist = file.at("public").boolean().value_or(false);
    std::string rules = "{";
    const auto fields = file.value.get_object();
    for (auto field : fields.value_unsafe()) {
        if (field.key == "name" || field.key == "comment" || field.key == "public") continue;
        if (rules.size() > 1) rules += ',';
        rules += jsonString(field.key) + ":" + simdjson::minify(field.value);
    }
    auto definition = parseJson(rules + "}");
    playlist.rules = windowsLines(simdjson::prettify(definition.value.value_unsafe(), 2));
    return playlist;
}

std::string md5(const std::string& value) {
    BCRYPT_ALG_HANDLE algorithm = nullptr;
    unsigned char digest[16];
    if (BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_MD5_ALGORITHM, nullptr, 0))
        throw Error("Windows could not initialize Subsonic token authentication.");
    BCRYPT_HASH_HANDLE hash = nullptr;
    auto status = BCryptCreateHash(algorithm, &hash, nullptr, 0, nullptr, 0, 0);
    if (BCRYPT_SUCCESS(status)) {
        status = BCryptHashData(hash, reinterpret_cast<PUCHAR>(const_cast<char*>(value.data())),
                                static_cast<ULONG>(value.size()), 0);
        if (BCRYPT_SUCCESS(status)) status = BCryptFinishHash(hash, digest, sizeof(digest), 0);
        BCryptDestroyHash(hash);
    }
    BCryptCloseAlgorithmProvider(algorithm, 0);
    if (!BCRYPT_SUCCESS(status)) throw Error("Windows could not create a Subsonic token.");
    return hex(digest, sizeof(digest));
}

std::string queryString(const Parameters& parameters) {
    if (parameters.empty()) return {};
    std::vector<UriQueryListA> list(parameters.size());
    for (std::size_t i = 0; i < list.size(); ++i) {
        const auto& [key, value] = parameters[i];
        if (key.find('\0') != key.npos || value.find('\0') != value.npos) {
            std::string query;
            for (const auto& [k, v] : parameters) {
                query += query.empty() ? '?' : '&';
                appendEscaped(query, k);
                query += '=';
                appendEscaped(query, v);
            }
            return query;
        }
        list[i] = {key.c_str(), value.c_str(), i + 1 < list.size() ? &list[i + 1] : nullptr};
    }
    char* raw = nullptr;
    if (uriComposeQueryMallocExA(&raw, list.data(), URI_FALSE, URI_FALSE) != URI_SUCCESS)
        throw Error("The request URL could not be encoded.");
    std::unique_ptr<char, decltype(&std::free)> query(raw, &std::free);
    return std::string("?") + query.get();
}

std::string jsonString(std::string_view value) {
    simdjson::builder::string_builder builder;
    builder.escape_and_append_with_quotes(value);
    return finishJson(builder);
}

std::string navidromeLoginBody(std::string_view user, std::string_view password) {
    const std::pair<std::string_view, std::string_view> fields[] = {{"username", user}, {"password", password}};
    return encodeStringFields(fields);
}

std::string encodeSortTags(const SortTags& tags) {
    return tags.empty() ? std::string{} : encodeStringFields(tags);
}

static SortTags decodeTags(const std::string& text, MediaMetadata* metadata) {
    if (text.empty()) return {};
    auto parsed = parseJson(text);
    SortTags tags;
    auto object = parsed.value.get_object();
    if (!object.error())
        for (auto field : object.value_unsafe()) {
            Json value(field.value);
            if (metadata && field.key == "tagNames") {
                auto names = value.array();
                auto columns = parsed.at("tagValues").array();
                if (names.size() != columns.size()) continue;
                auto column = columns.begin();
                for (Json name : names) {
                    auto values = Json(*column).array();
                    ++column;
                    auto& stored = metadata->customTags[name.string()];
                    for (Json part : values) stored.push_back(part.string());
                }
            } else if (metadata && field.key == "missing") {
                metadata->missing = value.boolean().value_or(false);
            } else if (metadata && field.key == "tagValues") {
                continue;
            } else if (metadata && field.key == "rating_fraction") {
                auto fraction = value.number();
                if (fraction && *fraction >= 0 && *fraction <= 1) metadata->ratingFraction = fraction;
            } else if (metadata && field.key == "bpm") {
                readTempo(tags, value);
            } else if (metadata && (field.key == "year" || field.key == "releaseYear")) {
                tags.insert_or_assign(std::string(field.key), displayYearTag(value.string()));
            } else tags.insert_or_assign(std::string(field.key), value.string());
        }
    return tags;
}

SortTags decodeSortTags(const std::string& text) {
    return decodeTags(text, nullptr);
}

MediaMetadata decodeMediaMetadata(const std::string& text) {
    MediaMetadata metadata;
    metadata.tags = decodeTags(text, &metadata);
    return metadata;
}

std::string decimalText(double value) {
    char buffer[64];
    const auto result = std::to_chars(buffer, buffer + sizeof(buffer), value);
    return {buffer, result.ptr};
}

std::string encodeMediaMetadata(const MediaMetadata& metadata) {
    auto json = encodeSortTags(metadata.tags);
    if (metadata.missing) {
        if (json.empty()) json = "{";
        else json.back() = ',';
        json += "\"missing\":true}";
    }
    if (metadata.ratingFraction) {
        if (json.empty()) json = "{";
        else json.back() = ',';
        json += "\"rating_fraction\":" + decimalText(*metadata.ratingFraction) + "}";
    }
    if (!metadata.customTags.empty()) {
        // SQLite indexes the ordered names independently of their per-record values.
        std::string names, columns;
        for (const auto& [name, values] : metadata.customTags) {
            if (!names.empty()) { names += ','; columns += ','; }
            names += jsonString(name);
            columns += '[';
            for (size_t i = 0; i < values.size(); ++i) {
                if (i) columns += ',';
                columns += jsonString(values[i]);
            }
            columns += ']';
        }
        if (json.empty()) json = "{";
        else json.back() = ',';
        json += "\"tagNames\":[" + names + "],\"tagValues\":[" + columns + "]}";
    }
    return json;
}

bool matches(std::wstring_view text, std::wstring_view query) {
    if (query.empty()) return true;
    return !text.empty() && FindNLSStringEx(LOCALE_NAME_INVARIANT,
        FIND_FROMSTART | NORM_IGNORECASE, text.data(), static_cast<int>(text.size()),
        query.data(), static_cast<int>(query.size()), nullptr, nullptr, nullptr, 0) >= 0;
}

bool matches(const std::string& value, const std::wstring& query) {
    return query.empty() || matches(wide(value), query);
}

std::string playlistTitle(const Track& track) {
    auto title = track.title.empty() ? track.id : track.title;
    return track.artist.empty() ? title : track.artist + " - " + title;
}

std::wstring wide(std::string_view value) {
    if (value.empty()) return {};
    int length = MultiByteToWideChar(CP_UTF8, 0, value.data(), static_cast<int>(value.size()), nullptr, 0);
    std::wstring result(length, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, value.data(), static_cast<int>(value.size()), result.data(), length);
    return result;
}

std::string utf8(std::wstring_view value) {
    if (value.empty()) return {};
    int length = WideCharToMultiByte(CP_UTF8, 0, value.data(), static_cast<int>(value.size()),
                                     nullptr, 0, nullptr, nullptr);
    std::string result(length, '\0');
    WideCharToMultiByte(CP_UTF8, 0, value.data(), static_cast<int>(value.size()),
                       result.data(), length, nullptr, nullptr);
    return result;
}

std::string randomHex() {
    unsigned char data[16];
    if (BCryptGenRandom(nullptr, data, sizeof(data), BCRYPT_USE_SYSTEM_PREFERRED_RNG))
        throw Error("Windows could not generate random data.");
    return hex(data, sizeof(data));
}

std::int64_t nowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

std::string normalizeUrl(std::string url) {
    if (url.find_first_of("?#\\ \t\r\n") != std::string::npos ||
        url.find('\0') != std::string::npos)
        throw Error("Use the server base URL, including any installation subpath.");
    splitUrl(wide(url));
    while (!url.empty() && url.back() == '/') url.pop_back();
    return url;
}

bool sameServerEndpoint(const std::string& savedUrl, const std::string& editedUrl, bool allowHttpsUpgrade) {
    if (savedUrl == editedUrl) return true;
    try {
        const auto saved = splitUrl(wide(savedUrl));
        const auto edited = splitUrl(wide(normalizeUrl(editedUrl)));
        if (_wcsicmp(saved.host.c_str(), edited.host.c_str()) || saved.target != edited.target) return false;
        if (saved.secure == edited.secure) return saved.port == edited.port;
        return allowHttpsUpgrade && edited.secure && (saved.port == edited.port ||
            (saved.port == INTERNET_DEFAULT_HTTP_PORT && edited.port == INTERNET_DEFAULT_HTTPS_PORT));
    } catch (const Error&) {
        // The settings dialog also checks incomplete addresses as the user types.
        return false;
    }
}

bool acceptsExtension(const InputExtensions& inputs, std::string suffix) {
    std::transform(suffix.begin(), suffix.end(), suffix.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return inputs.count(suffix) != 0;
}

bool acceptsCodec(const InputExtensions& inputs, std::string_view codec) {
    return std::any_of(std::begin(audioFormats), std::end(audioFormats), [&](const AudioFormat& f) {
        return f.codec == codec && !playableSuffix(inputs, f).empty();
    });
}

std::shared_ptr<void> HttpClient::connection(const std::wstring& host, INTERNET_PORT port, bool secure) {
    std::scoped_lock lock(mutex_);
    auto found = std::find_if(origins_.begin(), origins_.end(), [&](const Origin& origin) {
        return origin.port == port && origin.secure == secure && !_wcsicmp(origin.host.c_str(), host.c_str());
    });
    if (found != origins_.end()) {
        origins_.splice(origins_.begin(), origins_, found);
        return found->handle;
    }
    if (!session_) {
        InternetHandle session(WinHttpOpen(L"ml_tangerinestream/" TS_VERSION_STRING, WINHTTP_ACCESS_TYPE_NO_PROXY,
                                           WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0));
        if (!session || !WinHttpSetTimeouts(session.get(), 3000, 4000, 4000, 5000)) networkError();
        session_ = std::move(session);
    }
    InternetHandle handle(WinHttpConnect(session_.get(), host.c_str(), port, 0));
    if (!handle) networkError();
    origins_.push_front({host, port, secure, std::shared_ptr<void>(std::move(handle))});
    constexpr size_t maxIdleOrigins = 16;
    if (origins_.size() > maxIdleOrigins) origins_.pop_back();
    return origins_.front().handle;
}

Response::Response(HttpClient& http, const std::string& url, const wchar_t* method,
                   const std::wstring& headers, const std::string& body) {
    auto address = splitUrl(wide(url));
    connection_ = http.connection(address.host, address.port, address.secure);
    request_.reset(WinHttpOpenRequest(connection_.get(), method, address.target.c_str(),
        nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
        WINHTTP_FLAG_ESCAPE_DISABLE | (address.secure ? WINHTTP_FLAG_SECURE : 0)));
    if (!request_) networkError();
    DWORD disable = WINHTTP_DISABLE_REDIRECTS | WINHTTP_DISABLE_COOKIES | WINHTTP_DISABLE_AUTHENTICATION;
    if (!WinHttpSetOption(request_.get(), WINHTTP_OPTION_DISABLE_FEATURE, &disable, sizeof(disable)))
        networkError();
    auto length = static_cast<DWORD>(body.size());
    if (!WinHttpSendRequest(request_.get(), headers.c_str(), static_cast<DWORD>(headers.size()),
        length ? const_cast<char*>(body.data()) : nullptr, length, length, 0) ||
        !WinHttpReceiveResponse(request_.get(), nullptr)) networkError();
    DWORD size = sizeof(status);
    if (!WinHttpQueryHeaders(request_.get(), WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                            nullptr, &status, &size, nullptr)) networkError();
}

Response::~Response() = default;

namespace {
std::string readHeader(HINTERNET request, DWORD id, const wchar_t* name) {
    DWORD size = 0;
    WinHttpQueryHeaders(request, id, name, nullptr, &size, nullptr);
    if (GetLastError() != ERROR_INSUFFICIENT_BUFFER || size > 32768) return {};
    std::wstring result(size / sizeof(wchar_t), L'\0');
    if (!WinHttpQueryHeaders(request, id, name, result.data(), &size, nullptr)) return {};
    result.resize(size / sizeof(wchar_t));
    if (result.find_first_of(L"\r\n") != std::wstring::npos) return {};
    return utf8(result);
}
} // namespace

std::string Response::header(DWORD id) const { return readHeader(request_.get(), id, nullptr); }
std::string Response::header(const wchar_t* name) const {
    return readHeader(request_.get(), WINHTTP_QUERY_CUSTOM, name);
}

std::optional<bool> Response::allowsMethod(std::string_view method) const {
    bool present = false;
    DWORD index = 0;
    for (;;) {
        wchar_t value[256]{};
        DWORD size = sizeof(value);
        if (!WinHttpQueryHeaders(request_.get(),WINHTTP_QUERY_ALLOW,nullptr,value,&size,&index)) break;
        present = true;
        const auto header = utf8(std::wstring_view(value,size/sizeof(wchar_t)));
        std::string_view remaining(header);
        while (!remaining.empty()) {
            auto comma = remaining.find(',');
            auto entry = remaining.substr(0,comma);
            auto first = entry.find_first_not_of(" \t"), last = entry.find_last_not_of(" \t");
            if (first != entry.npos && entry.substr(first,last-first+1) == method) return true;
            if (comma == remaining.npos) break;
            remaining.remove_prefix(comma+1);
        }
    }
    return present ? std::optional<bool>(false) : std::nullopt;
}

DWORD Response::read(void* buffer, DWORD size) {
    DWORD count;
    if (!WinHttpReadData(request_.get(), buffer, size, &count)) networkError();
    return count;
}

std::string Response::text(std::size_t limit) {
    std::string result;
    char buffer[8192];
    while (auto count = read(buffer, sizeof(buffer))) {
        if (result.size() + count > limit) throw Error("The server response is too large.");
        result.append(buffer, count);
    }
    return result;
}

std::unique_ptr<ServerApi> HttpClient::connect(const Server& server) {
    if (server.isNavidrome()) return std::make_unique<Navidrome>(*this, server, softwareObserver_);
    return std::make_unique<Subsonic>(*this, server, softwareObserver_);
}

} // namespace tangerine
