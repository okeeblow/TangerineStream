#pragma once
#include "demo.hpp"
#include <mutex>

namespace demo {

// Editable playlists live for one imposter session. The exported music database stays read-only.
class SmartPlaylists {
public:
    explicit SmartPlaylists(const Fixture& music) : music_(music) {}
    std::string save(const std::string& id, const std::string& body);
    std::string get(const std::string& id, bool tracks) const;
    std::vector<std::string> headers(const std::string& filter) const;
    size_t append(const std::string& id, const std::string& body);
    std::vector<std::string> containing(const std::string& song) const;
    std::string entries(const std::string& id, int start, int end, bool single) const;
    void editEntry(const std::string& id, int position, int destination);
    bool erase(const std::string& id);
    std::string importM3U(const std::string& m3u);
    void artwork(const std::string& id, bool uploaded);
private:
    struct Playlist { std::string id, body; std::vector<std::string> songs; int revision = 1; bool uploaded = false; };
    std::string render(const Playlist& playlist, bool tracks) const;
    const Fixture& music_;
    mutable std::mutex mutex_;
    std::map<std::string, Playlist> lists_;
};
}
