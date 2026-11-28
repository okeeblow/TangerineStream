#include "catalog.hpp"
#include "network/server.hpp"

#include <wincred.h>
#include <algorithm>
#include <cstring>
#include <cwchar>
#include <fstream>
#include <iterator>
#include <limits>

namespace tangerine::winamp3 {
namespace {
namespace fs = std::filesystem;
constexpr size_t tracksPerAlbum = 4;

std::wstring setting(const fs::path& ini, const wchar_t* section, const wchar_t* key) {
    wchar_t value[2048];
    const DWORD count = GetPrivateProfileStringW(section, key, L"", value, std::size(value), ini.c_str());
    if (count == std::size(value) - 1) throw Error("The sampler setting is too long.");
    return {value, count};
}

std::string savedPassword(const std::wstring& target) {
    PCREDENTIALW credential = nullptr;
    if (target.empty() || !CredReadW(target.c_str(), CRED_TYPE_GENERIC, 0, &credential))
        throw Error("Could not read the server credential.");
    std::unique_ptr<CREDENTIALW, decltype(&CredFree)> entry(credential, CredFree);
    if (!entry->CredentialBlobSize || !entry->CredentialBlob)
        throw Error("The server credential has no password.");
    const auto* bytes = reinterpret_cast<const char*>(entry->CredentialBlob);
    size_t length = entry->CredentialBlobSize;
    // Credential Manager stores Windows passwords as UTF-16. Older preview
    // profiles can also point to a generic credential populated with UTF-8.
    if (length % sizeof(wchar_t) || (!std::memchr(bytes, 0, length) &&
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, bytes, static_cast<int>(length), nullptr, 0))) {
        return {bytes, length};
    }
    std::wstring password(length / sizeof(wchar_t), L'\0');
    std::memcpy(password.data(), bytes, length);
    if (!password.empty() && password.back() == L'\0') password.pop_back();
    return utf8(password);
}

std::wstring filenamePart(const std::string& text) {
    auto part = wide(text);
    for (auto& c : part) {
        if (c < 32 || std::wcschr(L"<>:\"/\\|?*", c)) c = L'_';
    }
    if (part.size() > 60) {
        part.resize(60);
        if (part.back() >= 0xd800 && part.back() <= 0xdbff) part.pop_back();
    }
    const auto end = part.find_last_not_of(L". ");
    return end == std::wstring::npos ? L"Untitled" : part.substr(0, end + 1);
}

bool cached(const fs::path& file) {
    return fs::is_regular_file(file) && fs::file_size(file) > 0;
}

void cacheMp3(HttpClient& http, ServerApi& api, const Track& track, const fs::path& file,
              const std::atomic_bool& stopping) {
    if (cached(file)) return;
    const auto stream = api.stream(track, {"mp3", 192}, {"mp3"});
    Response audio(http, stream.url, L"GET", L"");
    const auto type = audio.header(WINHTTP_QUERY_CONTENT_TYPE);
    if (audio.status != 200 || !_strnicmp(type.c_str(), "text/", 5) ||
        !_strnicmp(type.c_str(), "application/json", 16) || !_strnicmp(type.c_str(), "application/xml", 15))
        throw Error("The server did not return audio.");

    fs::create_directories(file.parent_path());
    fs::path partial = file;
    partial += L"." + wide(randomHex()) + L".part";
    try {
        std::ofstream output(partial, std::ios::binary);
        output.exceptions(std::ios::badbit | std::ios::failbit);
        char buffer[65536];
        std::uint64_t bytes = 0;
        while (!stopping) {
            const auto count = audio.read(buffer, sizeof(buffer));
            if (!count) break;
            output.write(buffer, count);
            bytes += count;
        }
        output.close();
        const auto length = audio.header(WINHTTP_QUERY_CONTENT_LENGTH);
        if (stopping || bytes == 0 || (!length.empty() && std::stoull(length) != bytes))
            throw Error("The MP3 download ended early.");
        fs::rename(partial, file);
    } catch (...) {
        std::error_code ignored;
        fs::remove(partial, ignored);
        if (!cached(file)) throw;
    }
}
} // namespace

void cacheAlbumSampler(const std::filesystem::path& profile, const std::atomic_bool& stopping,
                       std::vector<SamplerTrack>& tracks) {
    const auto ini = profile / L"preview.ini";
    if (!fs::exists(ini)) return;
    Server server;
    server.url = normalizeUrl(utf8(setting(ini, L"server", L"url")));
    server.user = utf8(setting(ini, L"server", L"user"));
    server.password = savedPassword(setting(ini, L"server", L"credential"));
    HttpClient http;
    auto api = http.connect(server);
    for (unsigned index = 1; !stopping; ++index) {
        const auto albumId = utf8(setting(ini, L"albums", std::to_wstring(index).c_str()));
        if (albumId.empty()) break;
        const auto album = api->browse({BrowseKind::albumTracks, albumId, {}}, {}, 0);
        const auto count = std::min(tracksPerAlbum, album.tracks.size());
        for (size_t i = 0; i < count && !stopping; ++i) {
            const auto& track = album.tracks[i];
            const auto& artist = track.albumArtist.empty() ? track.artist : track.albumArtist;
            const auto folder = filenamePart(artist) + L" - " + filenamePart(track.album);
            const auto filename = std::to_wstring(track.trackNumber) + L" - " + filenamePart(track.title) +
                                  L" [" + wide(md5(track.id).substr(0, 8)) + L"].mp3";
            const auto file = profile / L"Music" / folder / filename;
            cacheMp3(http, *api, track, file, stopping);
            const auto durationMs = std::clamp<std::int64_t>(std::int64_t(track.duration) * 1000, 0,
                                                            std::numeric_limits<int>::max());
            // Both players restore local playlist entries with the file: prefix.
            tracks.push_back({"file:" + utf8(file.wstring()), track.title, track.artist, track.album,
                              track.trackNumber, static_cast<int>(durationMs)});
        }
    }
}
} // namespace tangerine::winamp3
