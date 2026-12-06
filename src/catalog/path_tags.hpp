#pragma once

#include <charconv>
#include <string_view>

namespace tangerine {

inline bool blankTitle(std::string_view title) {
    return title.find_first_not_of(" \t\r\n") == title.npos;
}

inline std::string_view filenameStem(std::string_view path) {
    auto name = path.substr(path.find_last_of("/\\") + 1);
    if (name == "." || name == "..") return {};
    const auto dot = name.rfind('.');
    return dot == 0 ? name : name.substr(0, dot);
}

inline int folderDiscNumber(std::string_view path) {
    const auto slash = path.find_last_of("/\\");
    if (slash == path.npos || slash + 1 == path.size()) return 0;
    auto parent = path.substr(0, slash);
    parent.remove_prefix(parent.find_last_of("/\\") + 1);
    auto prefix = parent.find_first_of(" 0123456789");
    if (prefix != 2 && prefix != 4) return 0;
    char label[4]{};
    for (size_t i = 0; i < prefix; ++i)
        label[i] = parent[i] >= 'A' && parent[i] <= 'Z' ? parent[i] + ('a' - 'A') : parent[i];
    const std::string_view name(label, prefix);
    if (name != "cd" && name != "disc" && name != "disk") return 0;
    parent.remove_prefix(prefix);
    const auto digit = parent.find_first_not_of(' ');
    if (digit == parent.npos) return 0;
    int disc = 0;
    const auto end = parent.data() + parent.size();
    const auto parsed = std::from_chars(parent.data() + digit, end, disc);
    return parsed.ec == std::errc{} && parsed.ptr == end && disc > 0 ? disc : 0;
}

} // namespace tangerine
