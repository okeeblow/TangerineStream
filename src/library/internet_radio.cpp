#include "library/internet_radio.hpp"
#include "storage/store.hpp"

namespace tangerine {
namespace {
bool ready(const RadioRequests::Request& request) {
    return request.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
}
}

RadioRequests::Request RadioRequests::fetch(Store& store, HttpClient& http, const Server& server) {
    for (auto it = requests_.begin(); it != requests_.end();) {
        if (ready(it->second)) it = requests_.erase(it);
        else ++it;
    }
    const auto key = std::make_pair(server.id, server.connectionRevision);
    if (auto it = requests_.find(key); it != requests_.end()) return it->second;
    auto request = std::async(std::launch::async, [&store, &http, key] {
        auto account = store.server(key.first);
        if (!store.networkAvailable(account.id) || account.connectionRevision != key.second)
            throw Error("The server connection changed. Refresh Internet Radio.");
        auto stations = http.connect(account)->radioStations();
        if (store.server(account.id).connectionRevision != key.second)
            throw Error("The server connection changed. Refresh Internet Radio.");
        return stations;
    }).share();
    requests_.emplace(key, request);
    return request;
}

void StationList::load(RadioRequests& requests, Store& store, HttpClient& http, const Server& server) {
    const bool online = store.networkAvailable(server.id);
    online_.emplace(server.id, online);
    if (online) pending_.push_back({server.id, server.name, requests.fetch(store, http, server)});
    else report(server.name, "Server offline");
}

bool StationList::availabilityChanged(Store& store) const {
    for (const auto& [id, online] : online_)
        if (store.networkAvailable(id) != online) return true;
    return false;
}

void StationList::report(const std::string& server, const std::string& problem) {
    if (!problems_.empty()) problems_ += L"  |  ";
    problems_ += wide(server) + L": " + wide(problem);
}

std::wstring StationList::status(bool offline, bool searching, const std::wstring& summary) const {
    if (offline) return L"Internet Radio is unavailable offline.";
    if (!summary.empty()) return problems_.empty() ? summary : summary + L"  |  " + problems_;
    if (loading()) return L"Loading stations...";
    if (!problems_.empty()) return problems_;
    return searching ? L"No matching stations." : L"No playable stations.";
}

bool StationList::poll() {
    bool changed = false;
    for (auto it = pending_.begin(); it != pending_.end();) {
        if (!ready(it->request)) { ++it; continue; }
        changed = true;
        try {
            for (const auto& station : it->request.get())
                stations_.push_back({{BrowseKind::radio, station.streamUrl, station.name, it->server}, utf8(station.host), {}});
        } catch (const std::exception& e) {
            report(it->name, e.what());
        }
        it = pending_.erase(it);
    }
    return changed;
}

std::vector<LibraryItem> StationList::matching(const std::string& query) const {
    std::vector<LibraryItem> rows;
    auto filter = wide(query);
    for (const auto& station : stations_)
        if (filter.empty() || matches(station.target.title, filter) || matches(station.subtitle, filter))
            rows.push_back(station);
    return rows;
}
}
