#include "storage/connection_backup.hpp"
#include "network/server.hpp"
#include <simdjson.h>
#include <bcrypt.h>
#include <algorithm>
#include <array>
#include <fstream>

namespace tangerine {
namespace {

// Protected format v1: magic, 16-byte salt, 12-byte nonce, 16-byte GCM tag, ciphertext.
// Both formats carry the same UTF-8 document. Only the protected one may carry passwords.
constexpr std::string_view magic = "TSBACKUP1\r\n";
constexpr size_t maxFileBytes = 8 * MiB;
constexpr ULONG saltSize = 16, nonceSize = 12, tagSize = 16;
constexpr size_t headerSize = magic.size() + saltSize + nonceSize + tagSize;
constexpr ULONGLONG derivationRounds = 600000;
constexpr const char* viewNames[] = {"albums", "genres", "albumArtists", "artists", "folders", "playlists",
    "favorites", "tracks", "offline", "genreAlbums", "artistAlbums", "folderIndex", "directory",
    "albumTracks", "playlistTracks", "song", "radio"};
static_assert(std::size(viewNames) == static_cast<size_t>(BrowseKind::radio) + 1);

void cryptoCheck(NTSTATUS status) {
    if (status < 0) throw Error("Windows could not protect the server backup.");
}

struct Algorithm {
    BCRYPT_ALG_HANDLE handle = nullptr;
    Algorithm(LPCWSTR name, ULONG flags) { cryptoCheck(BCryptOpenAlgorithmProvider(&handle, name, nullptr, flags)); }
    ~Algorithm() { BCryptCloseAlgorithmProvider(handle, 0); }
};

std::string cryptDocument(std::string& input, const std::string& passphrase, bool encrypt) {
    if (passphrase.empty()) throw Error("Enter the backup passphrase.");
    if (!encrypt && input.size() <= headerSize) throw Error("The protected backup is incomplete.");
    const size_t payloadSize = encrypt ? input.size() : input.size() - headerSize;
    std::string output(encrypt ? headerSize + payloadSize : payloadSize, '\0');
    auto header = reinterpret_cast<PUCHAR>((encrypt ? output : input).data());
    auto salt = header + magic.size(), nonce = salt + saltSize, tag = nonce + nonceSize;
    if (encrypt) {
        std::copy(magic.begin(), magic.end(), header);
        cryptoCheck(BCryptGenRandom(nullptr, salt, saltSize + nonceSize, BCRYPT_USE_SYSTEM_PREFERRED_RNG));
    }
    Algorithm hash(BCRYPT_SHA256_ALGORITHM, BCRYPT_ALG_HANDLE_HMAC_FLAG);
    Algorithm aes(BCRYPT_AES_ALGORITHM, 0);
    cryptoCheck(BCryptSetProperty(aes.handle, BCRYPT_CHAINING_MODE,
        reinterpret_cast<PUCHAR>(const_cast<wchar_t*>(BCRYPT_CHAIN_MODE_GCM)), sizeof(BCRYPT_CHAIN_MODE_GCM), 0));
    std::array<UCHAR, 32> keyBytes{};
    const auto derived = BCryptDeriveKeyPBKDF2(hash.handle, reinterpret_cast<PUCHAR>(const_cast<char*>(passphrase.data())),
        static_cast<ULONG>(passphrase.size()), salt, saltSize, derivationRounds, keyBytes.data(), keyBytes.size(), 0);
    BCRYPT_KEY_HANDLE key = nullptr;
    const auto status = derived < 0 ? derived : BCryptGenerateSymmetricKey(aes.handle, &key,
        nullptr, 0, keyBytes.data(), keyBytes.size(), 0);
    SecureZeroMemory(keyBytes.data(), keyBytes.size());
    cryptoCheck(status);
    BCRYPT_AUTHENTICATED_CIPHER_MODE_INFO info;
    BCRYPT_INIT_AUTH_MODE_INFO(info);
    info.pbNonce = nonce; info.cbNonce = nonceSize;
    info.pbTag = tag; info.cbTag = tagSize;
    const ULONG size = static_cast<ULONG>(payloadSize);
    auto source = reinterpret_cast<PUCHAR>(input.data()) + (encrypt ? 0 : headerSize);
    auto destination = reinterpret_cast<PUCHAR>(output.data()) + (encrypt ? headerSize : 0);
    ULONG written = 0;
    const auto result = encrypt ? BCryptEncrypt(key, source, size, &info, nullptr, 0, destination, size, &written, 0)
                                : BCryptDecrypt(key, source, size, &info, nullptr, 0, destination, size, &written, 0);
    BCryptDestroyKey(key);
    if (encrypt) SecureZeroMemory(input.data(), input.size());
    if (result < 0 || written != size) {
        SecureZeroMemory(output.data(), output.size());
        throw Error(encrypt ? "Windows could not encrypt the backup." :
                              "The passphrase did not unlock this backup. Check the passphrase and the file.");
    }
    return output;
}

const char* boolean(bool value) { return value ? "true" : "false"; }

std::string qualityJson(const StreamQuality& quality) {
    return "{\"format\":" + jsonString(quality.format) + ",\"kbps\":" + std::to_string(quality.kbps) + "}";
}

std::string encode(const ConnectionBackup& backup, bool passwords) {
    std::string data = "{\n  \"format\": \"Tangerine Stream\",\n  \"version\": 1,\n  \"settings\": {\"rollingMiB\":" +
        std::to_string(backup.rollingMiB) + ",\"sharedRoot\":" + boolean(backup.sharedRoot) +
        ",\"offline\":" + boolean(backup.library.offline) + ",\"coverSize\":" + std::to_string(backup.library.coverSize) +
        ",\"inputLayout\":" + jsonString(backup.library.inputLayout) + ",\"views\":{";
    bool comma = false;
    for (size_t i = 0; i < std::size(viewNames); ++i) {
        const auto kind = static_cast<BrowseKind>(i);
        auto view = backup.library.views.find(kind);
        auto order = backup.library.orders.find(kind);
        if (view == backup.library.views.end() && order == backup.library.orders.end()) continue;
        if (comma) data += ',';
        comma = true;
        data += jsonString(viewNames[i]) + ":{\"layout\":" +
            (view == backup.library.views.end() || view->second.empty() ? "{}" : encodeSortTags(view->second)) +
            ",\"sort\":" + jsonString(order == backup.library.orders.end() ? "" : order->second) + "}";
    }
    data += "}},\n  \"servers\": [";
    comma = false;
    // Earlier v1 readers require a native flag. False lets them open any restored connection.
    for (const auto& server : backup.servers) {
        if (comma) data += ',';
        comma = true;
        data += "\n    {\"name\":" + jsonString(server.name) + ",\"url\":" + jsonString(normalizeUrl(server.url)) +
            ",\"username\":" + jsonString(server.user) + ",\"native\":false" +
            ",\"cacheFavorites\":" + boolean(server.cacheFavorites) + ",\"upgradeFavorites\":" + boolean(server.upgradeFavorites) +
            ",\"unmetered\":" + qualityJson(server.unmetered) + ",\"metered\":" + qualityJson(server.metered);
        if (passwords) data += ",\"password\":" + jsonString(server.password);
        data += "}";
    }
    return data + "\n  ]\n}\n";
}

using Json = simdjson::dom::element;

template<class T>
T required(simdjson::simdjson_result<T> result) {
    T value{};
    if (std::move(result).get(value)) throw Error("A setting in this backup is missing or has the wrong type.");
    return value;
}

int number(Json entry, int limit) {
    auto value = required(entry.get_int64());
    if (value < 0 || value > limit) throw Error("A number in this backup is outside its allowed range.");
    return static_cast<int>(value);
}

std::string textValue(Json entry, size_t maxCharacters) {
    const auto text = required(entry.get_string());
    if (text.find('\0') != text.npos || wide(text).size() > maxCharacters)
        throw Error("A text field in this backup is invalid or too long.");
    return std::string(text);
}

StreamQuality readQuality(Json entry) {
    const auto format = textValue(required(entry["format"]), 16);
    constexpr std::string_view formats[] = {"auto","raw","mp3","opus","aac","vorbis","flac","wav"};
    if (std::find(std::begin(formats), std::end(formats), format) == std::end(formats))
        throw Error("This backup uses an unknown streaming format.");
    return {format, number(required(entry["kbps"]), 99999)};
}

} // namespace

bool protectedBackup(std::string_view bytes) { return bytes.substr(0, magic.size()) == magic; }

std::string readBackupFile(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary | std::ios::ate);
    const auto size = input.tellg();
    if (size <= 0 || size > static_cast<std::streamoff>(maxFileBytes))
        throw Error("Choose a readable Tangerine Stream backup of up to 8 MiB.");
    std::string data(static_cast<size_t>(size), '\0');
    input.seekg(0);
    if (!input.read(data.data(), size)) throw Error("The backup could not be read.");
    return data;
}

ConnectionBackup decodeBackup(std::string bytes, const std::string& passphrase) {
    const bool passwords = protectedBackup(bytes);
    if (passwords) bytes = cryptDocument(bytes, passphrase, false);
    simdjson::dom::parser parser;
    Json root;
    const auto error = parser.parse(bytes).get(root);
    if (passwords) SecureZeroMemory(bytes.data(), bytes.size());
    std::string_view format;
    if (error || root["format"].get(format) || format != "Tangerine Stream")
        throw Error("Choose a Tangerine Stream connection backup.");
    if (required(root["version"].get_int64()) != 1) throw Error("This backup version is not supported.");
    ConnectionBackup backup;
    const Json settings = required(root["settings"]);
    backup.sharedRoot = required(settings["sharedRoot"].get_bool());
    backup.rollingMiB = number(required(settings["rollingMiB"]), 1048576);
    auto& library = backup.library;
    auto layout = settings["inputLayout"];
    if (layout.error() != simdjson::NO_SUCH_FIELD) {
        library.inputLayout = textValue(required(layout), 16);
        if (library.inputLayout != "automatic" && library.inputLayout != "traditional" && library.inputLayout != "touch")
            throw Error("Unknown input layout in the backup.");
    }
    library.offline = required(settings["offline"].get_bool());
    library.coverSize = number(required(settings["coverSize"]), 600);
    if (library.coverSize && library.coverSize < 100) throw Error("The cover size in this backup is too small.");
    for (const auto& field : required(settings["views"].get_object())) {
        const auto name = std::find(std::begin(viewNames), std::end(viewNames), field.key);
        if (name == std::end(viewNames)) continue;
        const auto kind = static_cast<BrowseKind>(name - std::begin(viewNames));
        for (const auto& setting : required(field.value["layout"].get_object()))
            library.views[kind].emplace(setting.key, textValue(setting.value, 16384));
        library.orders[kind] = textValue(required(field.value["sort"]), 1024);
    }
    for (auto entry : required(root["servers"].get_array())) {
        Server s;
        s.url = normalizeUrl(textValue(required(entry["url"]), 512));
        s.user = textValue(required(entry["username"]), 160);
        if (s.user.empty()) throw Error("A server in this backup has no username.");
        s.name = textValue(required(entry["name"]), 1024); // Also accepts a generated username @ URL.
        s.fillMissingName();
        s.cacheFavorites = required(entry["cacheFavorites"].get_bool());
        s.upgradeFavorites = required(entry["upgradeFavorites"].get_bool());
        s.unmetered = readQuality(required(entry["unmetered"]));
        s.metered = readQuality(required(entry["metered"]));
        if (passwords) s.password = textValue(required(entry["password"]), 512);
        for (const auto& other : backup.servers)
            if (other.user == s.user && sameServerEndpoint(other.url, s.url, false))
                throw Error("This backup lists the same server and username twice.");
        backup.servers.push_back(std::move(s));
    }
    return backup;
}

void writeBackupFile(const std::filesystem::path& path, const ConnectionBackup& backup, const std::string& passphrase) {
    auto data = encode(backup, !passphrase.empty());
    if (data.size() + headerSize > maxFileBytes) throw Error("The backup exceeds 8 MiB.");
    if (!passphrase.empty()) data = cryptDocument(data, passphrase, true);
    wchar_t temporary[MAX_PATH]{};
    if (!GetTempFileNameW(path.parent_path().c_str(), L"tsb", 0, temporary))
        throw Error("Windows could not create a backup in this folder.");
    std::ofstream output(temporary, std::ios::binary | std::ios::trunc);
    output.write(data.data(), static_cast<std::streamsize>(data.size()));
    output.close();
    if (!output || !MoveFileExW(temporary, path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(temporary);
        throw Error("The backup could not be saved.");
    }
}

} // namespace tangerine
