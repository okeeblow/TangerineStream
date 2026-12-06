#pragma once

#include "catalog/path_tags.hpp"
#include "core/model.hpp"
#include <charconv>

namespace tangerine {

// A server can return its filename as Title even when the file has no music tags.
inline std::string_view untaggedFilename(const Track& track) {
    const auto& tags = track.metadata.tags;
    if (!blankTitle(track.artist) || !blankTitle(track.albumArtist) || !blankTitle(track.album) ||
        !blankTitle(track.genre) || track.year || track.trackNumber || (track.discNumber && !tags.count("folderDisc")) ||
        tags.count("bpm") || !track.metadata.customTags.empty()) return {};
    if (auto comment = tags.find("comment"); comment != tags.end() && !blankTitle(comment->second)) return {};
    if (auto path = tags.find("path"); path != tags.end()) {
        const std::string_view file = path->second;
        const auto stem = filenameStem(file);
        if (tags.count("filenameTitle") || track.title == stem || track.title == file.substr(file.find_last_of("/\\") + 1))
            return stem;
        return {};
    }
    if (tags.count("filenameTitle")) return track.title;
    const std::string_view title = track.title;
    const auto dot = title.rfind('.');
    if (dot != title.npos && !track.suffix.empty() && !_stricmp(track.title.c_str() + dot + 1, track.suffix.c_str()))
        return filenameStem(title);
    return {};
}

inline std::vector<std::string_view> filenameParts(std::string_view stem) {
    // Require whitespace around the dash so punctuation within a credit stays intact.
    std::vector<std::string_view> parts;
    constexpr std::string_view space = " \t";
    size_t start = 0;
    for (size_t i = 0; i <= stem.size(); ++i) {
        size_t dash = 0;
        if (i < stem.size()) {
            if (!i || space.find(stem[i-1]) == space.npos) continue;
            const auto rest = stem.substr(i);
            if (rest.front() == '-') dash = 1;
            else if (rest.substr(0, 3) == "\xe2\x80\x93" || rest.substr(0, 3) == "\xe2\x80\x94") dash = 3; // en/em dash
            if (!dash || i + dash >= stem.size() || space.find(stem[i+dash]) == space.npos) continue;
        }
        auto part = stem.substr(start, i - start);
        const auto first = part.find_first_not_of(space);
        if (first == part.npos) return {};
        parts.push_back(part.substr(first, part.find_last_not_of(space) - first + 1));
        start = i + dash;
    }
    if (parts.size() < 2) parts.clear();
    return parts;
}

inline constexpr std::string_view filenameFieldPrefix = "filename.";
inline constexpr std::string_view filenameTitleField = "filename.title";
inline bool isFilenameField(std::string_view key) {
    return key.substr(0, filenameFieldPrefix.size()) == filenameFieldPrefix;
}

inline std::string filenameCell(const Track& track, std::string_view key) {
    const auto parts = filenameParts(untaggedFilename(track));
    if (parts.empty()) return {};
    if (key == filenameTitleField) return std::string(parts.back());
    key.remove_prefix(filenameFieldPrefix.size());
    size_t index = 0;
    const auto end = key.data() + key.size();
    const auto parsed = std::from_chars(key.data(), end, index);
    if (parsed.ec != std::errc{} || parsed.ptr != end || index >= parts.size() - 1) return {};
    return std::string(parts[index]);
}
}
