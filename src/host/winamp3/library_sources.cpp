#include "library_sources.hpp"
#include "studio/api.h"
#include "studio/services/svc_objectdir.h"
#include <cstring>

namespace tangerine::winamp3 {
namespace {
svc_objectDir* directory = nullptr;
std::map<Id, ObjectHandle> entries;

svc_objectDir* queryDirectory(ComponentAPI* host) {
    const auto type = svc_objectDir::getServiceType();
    for (int i = 0; i < host->service_getNumServices(type); ++i) {
        auto* factory = host->service_enumService(type, i);
        auto* service = factory ? static_cast<svc_objectDir*>(factory->getInterface()) : nullptr;
        if (!service) continue;
        host->service_clientLock(service);
        const auto* name = service->getDirType();
        if (name && !std::strcmp(name, "querydir")) return service;
        host->service_release(service);
    }
    return nullptr;
}
}

bool updateLibrarySources(ComponentAPI* host, Profiles& profiles) {
    if (!directory) directory = queryDirectory(host);
    if (!directory) return false;
    bool changed = false;
    std::set<Id> configured;
    for (const auto& server : profiles.list()) {
        configured.insert(server.id);
        auto existing = entries.find(server.id);
        if (existing != entries.end()) {
            const char* label = directory->getObjectLabel(existing->second);
            if (!label || server.name != label)
                changed |= directory->setObjectLabel(existing->second, server.name.c_str()) != 0;
            continue;
        }
        // A trailing separator keeps adjacent server directories distinct.
        const auto prefix = "file:" + utf8(profiles.musicDirectory(server.id).wstring()) + "\\";
        std::string query = "playstring begins \"";
        for (char c : prefix) {
            if (c == '%') query += "%25";
            else query += c;
        }
        query += '"';
        const auto handle = directory->insertObject(query.c_str(), server.name.c_str());
        if (handle != INVALID_OBJECT_HANDLE) {
            entries.emplace(server.id, handle);
            changed = true;
        }
    }
    for (auto it = entries.begin(); it != entries.end();) {
        if (configured.count(it->first)) { ++it; continue; }
        directory->removeObject(it->second);
        it = entries.erase(it);
        changed = true;
    }
    return changed;
}

void releaseLibrarySources(ComponentAPI* host) {
    if (!directory) return;
    for (const auto& entry : entries) directory->removeObject(entry.second);
    entries.clear();
    host->service_release(directory);
    directory = nullptr;
}
}
