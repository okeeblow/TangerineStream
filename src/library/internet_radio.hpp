#pragma once

#include "network/server.hpp"
#include <future>

namespace tangerine {
class Store;

// Keep outstanding HTTP requests alive when the host destroys a view. Leaving
// Internet Radio must not wait for a slow server or stall local catalog reads.
class RadioRequests {
public:
    using Request = std::shared_future<std::vector<RadioStation>>;
    Request fetch(Store& store, HttpClient& http, const Server& server);
private:
    std::map<std::pair<Id, std::int64_t>, Request> requests_;
};

class StationList {
public:
    void load(RadioRequests& requests, Store& store, HttpClient& http, const Server& server);
    bool availabilityChanged(Store& store) const;
    bool poll();
    bool loading() const { return !pending_.empty(); }
    std::vector<LibraryItem> matching(const std::string& query) const;
    std::wstring status(bool offline, bool searching, const std::wstring& summary) const;
private:
    struct Pending {
        Id server;
        std::string name;
        RadioRequests::Request request;
    };
    void report(const std::string& server, const std::string& problem);
    std::map<Id, bool> online_;
    std::wstring problems_;
    std::vector<Pending> pending_;
    std::vector<LibraryItem> stations_;
};
}
