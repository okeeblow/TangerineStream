#pragma once

#include "storage/store.hpp"
#include <condition_variable>
#include <deque>
#include <functional>
#include <set>
#include <thread>

struct IWICImagingFactory;
class api_service;

namespace tangerine {

struct Thumbnail {
    int row;
    std::vector<std::uint32_t> pixels;
    std::pair<Id, std::string> cover;
    std::int64_t nextCheckMs = 0;
    bool cacheOnly = false;
};

class HttpClient;

class ArtworkLoader {
public:
    static constexpr UINT readyMessage = WM_APP + 3;
    const UINT coverReadyMessage;
    const UINT lyricsReadyMessage;
    using Generation = std::uint64_t;

    ArtworkLoader(Store& store, HttpClient& http, HWND player, api_service* services);
    ~ArtworkLoader();
    ArtworkLoader(const ArtworkLoader&) = delete;
    ArtworkLoader& operator=(const ArtworkLoader&) = delete;

    Generation reset(HWND view);
    void cancel(Generation generation);
    void setViewport(Generation generation, int size, const std::function<LibraryItem(int)>& itemAt,
                     const std::vector<int>& rowsInPriorityOrder, std::size_t visibleCount, bool scrollingFast = false);
    using CoverKeys = std::set<std::pair<Id, std::string>>;
    std::vector<Thumbnail> take(Generation generation, CoverKeys* changed = nullptr);
    void requestTrack(Id key, bool priority = false);
    void stageCover(const Track& track, bool changed = false);
    std::string trackArtwork(const Track& track);

private:
    struct Request {
        Generation generation;
        int row;
        int size;
        LibraryItem item;
        Id track = 0;
        std::string artistTile{};
        bool cacheOnly = false;
    };

    Store& store_;
    HttpClient& http_;
    const HWND player_;
    api_service* const services_;
    std::mutex mutex_;
    std::condition_variable ready_;
    std::condition_variable trackCoverReady_;
    std::vector<std::thread> workers_;
    std::deque<Request> requests_;
    std::deque<Request> rechecks_;
    CoverKeys changedCovers_;
    std::uint64_t coverRevision_ = 0;
    std::set<int> startedRows_; // In flight or waiting for the view to collect.
    std::set<int> visibleRows_; // Missing visible tiles, until collected by the view.
    unsigned backgroundLoads_ = 0;
    struct TrackRequest { Id key; bool priority; };
    std::deque<TrackRequest> tracks_;
    std::map<Id, bool> pendingTracks_; // True once this request's cover lookup has finished.
    std::map<Id, bool> prefetchingTracks_; // Promote a running prefetch after it finishes.
    std::vector<Thumbnail> complete_;
    HWND view_ = nullptr;
    Generation generation_ = 0;
    bool stopping_ = false;

    void load();
    bool workAvailable() const;
    void loadArtist(const Request& request, IWICImagingFactory* factory, Thumbnail& thumbnail,
                    std::vector<Request>& rechecks);
    void loadTrack(Id key, bool requested, IWICImagingFactory* factory);
    void refreshCover(const Request& request, IWICImagingFactory* factory);
    void notifyPlayer(UINT message, Id key);
    void stop();
};

HBITMAP thumbnailBitmap(int size, const std::vector<std::uint32_t>& pixels);
HBITMAP tintedResourceIcon(HINSTANCE module, int resource, int edgePx, COLORREF ink);

} // namespace tangerine
