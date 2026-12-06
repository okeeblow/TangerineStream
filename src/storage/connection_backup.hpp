#pragma once

#include "core/model.hpp"
#include <filesystem>

namespace tangerine {

struct LibraryPreferences {
    bool offline = false;
    int coverSize = 0;
    std::string inputLayout = "automatic";
    std::map<BrowseKind, SortTags> views;
    std::map<BrowseKind, std::string> orders;
};

struct ConnectionBackup {
    std::vector<Server> servers;
    int rollingMiB = 1024;
    bool sharedRoot = false;
    LibraryPreferences library;
};

std::string readBackupFile(const std::filesystem::path& path);
bool protectedBackup(std::string_view bytes);
ConnectionBackup decodeBackup(std::string bytes, const std::string& passphrase);
void writeBackupFile(const std::filesystem::path& path, const ConnectionBackup& backup, const std::string& passphrase);

} // namespace tangerine
