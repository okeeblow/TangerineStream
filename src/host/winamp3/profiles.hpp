#pragma once

#include "storage/store.hpp"

namespace tangerine::winamp3 {

class Profiles {
public:
    explicit Profiles(const std::filesystem::path& directory);
    std::vector<Server> list() { return store_.servers(); }
    bool enabled(Id id) const;
    std::vector<Server> enabledServers();
    Server connection(Id id) { return store_.server(id); }
    Id save(Server server, bool enabled = true);
    void remove(Id id);
    std::filesystem::path musicDirectory(Id id) const;
    const std::vector<std::string>& albumSelection(Id id) const;

private:
    void importPreview();
    std::filesystem::path directory_;
    Store store_;
    Id previewServer_ = 0;
    std::vector<std::string> previewAlbums_;
};

}
