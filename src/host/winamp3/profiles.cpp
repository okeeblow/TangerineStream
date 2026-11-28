#include "profiles.hpp"
#include "network/server.hpp"

#include <wincred.h>
#include <algorithm>
#include <cstring>
#include <iterator>

namespace tangerine::winamp3 {
namespace {
std::wstring setting(const std::filesystem::path& ini, const wchar_t* section, const wchar_t* key) {
    wchar_t value[2048];
    const DWORD count = GetPrivateProfileStringW(section, key, L"", value, std::size(value), ini.c_str());
    if (count == std::size(value) - 1) throw Error("The preview setting is too long.");
    return {value, count};
}

std::string previewPassword(const std::wstring& target) {
    PCREDENTIALW credential = nullptr;
    if (target.empty() || !CredReadW(target.c_str(), CRED_TYPE_GENERIC, 0, &credential)) return {};
    std::unique_ptr<CREDENTIALW, decltype(&CredFree)> entry(credential, CredFree);
    const auto* bytes = reinterpret_cast<const char*>(entry->CredentialBlob);
    const auto length = entry->CredentialBlobSize;
    if (!bytes || !length) return {};
    if (length % sizeof(wchar_t) || (!std::memchr(bytes, 0, length) &&
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, bytes, length, nullptr, 0))) return {bytes, length};
    std::wstring password(length / sizeof(wchar_t), L'\0');
    std::memcpy(password.data(), bytes, length);
    if (!password.empty() && !password.back()) password.pop_back();
    return utf8(password);
}
}

Profiles::Profiles(const std::filesystem::path& directory)
    : directory_(directory), store_(directory / L"Settings") {
    try {
        importPreview();
    } catch (const std::exception&) {
        // A damaged preview can be replaced through server setup.
    }
}

void Profiles::importPreview() {
    const auto ini = directory_ / L"preview.ini";
    if (!std::filesystem::is_regular_file(ini)) return;
    const auto migration = directory_ / L"Settings" / L"preview-import.ini";
    const auto imported = setting(migration, L"preview", L"server_id");
    if (!imported.empty()) previewServer_ = _wtoi64(imported.c_str());
    for (unsigned i = 1; ; ++i) {
        auto album = utf8(setting(ini, L"albums", std::to_wstring(i).c_str()));
        if (album.empty()) break;
        previewAlbums_.push_back(std::move(album));
    }
    if (previewServer_) return;
    Server server;
    server.url = utf8(setting(ini, L"server", L"url"));
    server.user = utf8(setting(ini, L"server", L"user"));
    if (server.url.empty() || server.user.empty()) return;
    for (const auto& saved : list()) {
        if (saved.user == server.user && sameServerEndpoint(saved.url, server.url)) previewServer_ = saved.id;
    }
    if (!previewServer_) {
        server.name = utf8(setting(ini, L"server", L"name"));
        if (server.name.empty()) {
            auto start = server.url.find("://");
            start = start == std::string::npos ? 0 : start + 3;
            server.name = server.url.substr(start, server.url.find('/', start) - start);
        }
        server.password = previewPassword(setting(ini, L"server", L"credential"));
        if (server.password.empty()) return;
        previewServer_ = save(std::move(server));
    }
    if (!WritePrivateProfileStringW(L"preview", L"server_id", std::to_wstring(previewServer_).c_str(), migration.c_str()))
        throw Error("Could not record the imported preview account.");
}

bool Profiles::enabled(Id id) const {
    const auto ini = directory_ / L"Settings" / L"servers.ini";
    return GetPrivateProfileIntW(L"enabled", std::to_wstring(id).c_str(), TRUE, ini.c_str()) != 0;
}

std::vector<Server> Profiles::enabledServers() {
    auto servers = list();
    servers.erase(std::remove_if(servers.begin(), servers.end(),
        [this](const Server& server) { return !enabled(server.id); }), servers.end());
    return servers;
}

Id Profiles::save(Server server, bool enable) {
    if (server.name.empty() || server.user.empty()) throw Error("Enter a display name and username.");
    server.url = normalizeUrl(std::move(server.url));
    std::vector<Id> removed;
    if (server.id) {
        for (const auto& current : list()) {
            if (current.id != server.id) continue;
            if (current.user != server.user || !sameServerEndpoint(current.url, server.url)) {
                if (server.password.empty()) throw Error("Enter the password for the new server or username.");
                removed.push_back(server.id);
                server.id = 0;
            }
            break;
        }
    }
    std::vector<Server> edited{std::move(server)};
    store_.saveProfiles(edited, store_.rollingMiB(), false, removed);
    const Id id = edited.front().id;
    if (enabled(id) != enable) {
        const auto ini = directory_ / L"Settings" / L"servers.ini";
        if (!WritePrivateProfileStringW(L"enabled", std::to_wstring(id).c_str(), enable ? nullptr : L"0", ini.c_str()))
            throw Error("The login was saved. Could not save the Enabled setting.");
    }
    return id;
}

void Profiles::remove(Id id) {
    std::vector<Server> none;
    store_.saveProfiles(none, store_.rollingMiB(), false, {id});
}

std::filesystem::path Profiles::musicDirectory(Id id) const {
    if (id == previewServer_) return directory_ / L"Music";
    return directory_ / L"Servers" / std::to_wstring(id) / L"Music";
}

const std::vector<std::string>& Profiles::albumSelection(Id id) const {
    static const std::vector<std::string> discoverAlbums;
    return id == previewServer_ ? previewAlbums_ : discoverAlbums;
}
}
