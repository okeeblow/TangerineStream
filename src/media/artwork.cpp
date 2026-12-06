#include "media/artwork.hpp"
#include "playback/playback.hpp"
#include "network/server.hpp"
#include "host/sdk_services.hpp"

#include <wincodec.h>
#include <wrl/client.h>
#include <api/service/svcs/svc_imgload.h>
#include <api/service/waservicefactory.h>
#include <algorithm>
#include <climits>
#include <utility>

namespace tangerine {
namespace {
using Microsoft::WRL::ComPtr;

constexpr int playbackCoverSize = 640;
constexpr auto playbackCoverWait = std::chrono::milliseconds(2500);
constexpr int artworkWorkers = 6;
constexpr unsigned maxBackgroundLoads = 2;

LibraryItem songArtwork(const Track& track) {
    return {{BrowseKind::song, track.id, track.title}, track.artist, track.coverId};
}

LibraryItem albumArtwork(Store& store, const Track& track) {
    return {{BrowseKind::albumTracks, track.albumId, track.album}, track.artist,
        store.albumCover(track.server, track.albumId)};
}

class ComApartment {
public:
    ComApartment() : initialized_(SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED))) {}
    ~ComApartment() { if (initialized_) CoUninitialize(); }
    explicit operator bool() const { return initialized_; }

private:
    bool initialized_;
};

struct CoverFrame {
    ComPtr<IWICStream> stream;
    ComPtr<IWICBitmapDecoder> decoder;
    ComPtr<IWICBitmapFrameDecode> frame;
    UINT width = 0, height = 0;

    HRESULT open(IWICImagingFactory* factory, std::string& bytes) {
        if (!factory || bytes.empty()) return E_FAIL;
        HRESULT hr = factory->CreateStream(&stream);
        if (SUCCEEDED(hr)) hr = stream->InitializeFromMemory(reinterpret_cast<BYTE*>(bytes.data()), static_cast<DWORD>(bytes.size()));
        if (SUCCEEDED(hr)) hr = factory->CreateDecoderFromStream(stream.Get(), nullptr, WICDecodeMetadataCacheOnDemand, &decoder);
        if (SUCCEEDED(hr)) hr = decoder->GetFrame(0, &frame);
        if (SUCCEEDED(hr)) hr = frame->GetSize(&width, &height);
        if (SUCCEEDED(hr) && (!width || !height || std::max(width, height) > INT_MAX)) return E_FAIL;
        return hr;
    }
};

// An empty optional denotes unreadable data. Zero means neither Windows nor the
// host reported dimensions; the native Album Art window can still use the bytes.
std::optional<int> coverLongestEdgePx(IWICImagingFactory* factory, api_service* services, std::string& data) {
    CoverFrame image;
    const auto hr = image.open(factory, data);
    if (SUCCEEDED(hr)) return static_cast<int>(std::max(image.width, image.height));
    if (hr != WINCODEC_ERR_COMPONENTNOTFOUND) return {};
    if (services) {
        const auto type = svc_imageLoader::getServiceType();
        const auto count = services->service_getNumServices(type);
        for (size_t i = 0; i < count; ++i) {
            auto* codec = services->service_enumService(type, i);
            if (!codec) continue;
            auto* reader = static_cast<svc_imageLoader*>(codec->getInterface(FALSE));
            if (!reader) continue;
            int width = 0, height = 0;
            const int bytes = static_cast<int>(data.size());
            if (reader->testData(data.data(), bytes)) reader->getDimensions(data.data(), bytes, &width, &height);
            codec->releaseInterface(reader);
            if (width > 0 && height > 0) return std::max(width, height);
        }
    }
    return 0;
}

std::string loadArtwork(Store& store, HttpClient& http, IWICImagingFactory* factory, api_service* services,
                        Id server, const LibraryItem& item, int targetEdgePx, std::int64_t& nextCheckMs,
                        bool cacheOnly = false) {
    auto cached = store.artwork(server, item);
    nextCheckMs = cached.nextCheckMs;
    if (cacheOnly) return std::move(cached.data);
    if (!cached.data.empty() && metadataCheckDue(nextCheckMs, nowMs())) return std::move(cached.data);
    if (!cached.canReuseFor(targetEdgePx) && !cached.data.empty() && !cached.cachedLongestEdgePx) {
        cached.cachedLongestEdgePx = coverLongestEdgePx(factory, services, cached.data).value_or(0);
        if (cached.cachedLongestEdgePx)
            store.recordCachedCoverEdge(server, item, cached.requestedMaxEdgePx, cached.cachedLongestEdgePx);
    }
    if (!cached.canReuseFor(targetEdgePx) && (!localLocation(item.target) || !item.coverId.empty()) && store.networkAvailable(server)) {
        try {
            auto data = http.connect(store.server(server))->cover(item, targetEdgePx);
            if (artworkExtension(data)) {
                auto receivedEdgePx = coverLongestEdgePx(factory, services, data);
                if (receivedEdgePx && (*receivedEdgePx || !cached.cachedLongestEdgePx)) {
                    nextCheckMs = nowMs() + metadataRecheckInterval.count();
                    return store.saveArtwork(server, item, targetEdgePx, *receivedEdgePx, std::move(data));
                }
            }
        } catch (const ConnectionError&) {
            store.connectionFailed(server);
        } catch (const Error&) {
            if (cached.data.empty()) throw;
        }
    }
    return std::move(cached.data);
}

std::vector<std::uint32_t> decode(IWICImagingFactory* factory, std::string& bytes, UINT size) {
    CoverFrame image;
    if (FAILED(image.open(factory, bytes)) || std::uint64_t(image.width) * image.height > 64'000'000) return {};
    ComPtr<IWICBitmapScaler> scaler;
    ComPtr<IWICFormatConverter> converter;
    UINT width = image.width, height = image.height;
    const auto longest = width > height ? width : height;
    width = std::max(1u, static_cast<UINT>(std::uint64_t(width) * size / longest));
    height = std::max(1u, static_cast<UINT>(std::uint64_t(height) * size / longest));
    IWICBitmapSource* source = image.frame.Get();
    if (longest != size) {
        if (FAILED(factory->CreateBitmapScaler(&scaler)) ||
            FAILED(scaler->Initialize(source, width, height, WICBitmapInterpolationModeFant))) return {};
        source = scaler.Get();
    }
    if (FAILED(factory->CreateFormatConverter(&converter)) ||
        FAILED(converter->Initialize(source, GUID_WICPixelFormat32bppPBGRA,
                    WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom))) return {};
    std::vector<std::uint32_t> scaled(width * height);
    if (FAILED(converter->CopyPixels(nullptr, width * sizeof(std::uint32_t),
                    static_cast<UINT>(scaled.size() * sizeof(std::uint32_t)),
                    reinterpret_cast<BYTE*>(scaled.data())))) return {};
    if (width == size && height == size) return scaled;
    std::vector<std::uint32_t> pixels(size * size);
    auto start = ((size - height) / 2) * size + (size - width) / 2;
    for (UINT row = 0; row < height; ++row)
        std::copy_n(scaled.data() + row * width, width, pixels.data() + start + row * size);
    return pixels;
}

} // namespace

ArtworkLoader::ArtworkLoader(Store& store, HttpClient& http, HWND player, api_service* services)
    : coverReadyMessage(RegisterWindowMessageW(L"ml_tangerinestream.coverReady")),
      lyricsReadyMessage(RegisterWindowMessageW(L"ml_tangerinestream.lyricsReady")),
      store_(store), http_(http), player_(player), services_(services) {
    try {
        for (int i = 0; i < artworkWorkers; ++i) workers_.emplace_back([this] { load(); });
    } catch (...) {
        stop();
        throw;
    }
}

ArtworkLoader::~ArtworkLoader() { stop(); }

void ArtworkLoader::stop() {
    {
        std::scoped_lock lock(mutex_);
        stopping_ = true;
    }
    ready_.notify_all();
    trackCoverReady_.notify_all();
    for (auto& worker : workers_) worker.join();
}

ArtworkLoader::Generation ArtworkLoader::reset(HWND view) {
    std::scoped_lock lock(mutex_);
    // The same view can remap rows while retaining their painted covers.
    if (view_ != view) {
        rechecks_.erase(std::remove_if(rechecks_.begin(), rechecks_.end(), [](const Request& r) { return !r.track; }), rechecks_.end());
        changedCovers_.clear();
    }
    view_ = view;
    requests_.clear();
    startedRows_.clear();
    visibleRows_.clear();
    complete_.clear();
    ready_.notify_all();
    return ++generation_;
}

void ArtworkLoader::cancel(Generation generation) {
    std::scoped_lock lock(mutex_);
    if (generation_ != generation) return;
    view_ = nullptr;
    requests_.clear();
    rechecks_.erase(std::remove_if(rechecks_.begin(), rechecks_.end(), [](const Request& r) { return !r.track; }), rechecks_.end());
    changedCovers_.clear();
    startedRows_.clear();
    visibleRows_.clear();
    complete_.clear();
    ready_.notify_all();
}

void ArtworkLoader::setViewport(Generation generation, int size, const std::function<LibraryItem(int)>& itemAt,
                                const std::vector<int>& rowsInPriorityOrder, std::size_t visibleCount, bool scrollingFast) {
    {
        std::scoped_lock lock(mutex_);
        if (!view_ || generation != generation_) return;
        requests_.clear();
        visibleRows_.clear();
        visibleRows_.insert(rowsInPriorityOrder.begin(), rowsInPriorityOrder.begin() + visibleCount);
        for (int row : rowsInPriorityOrder) {
            if (startedRows_.count(row)) continue;
            requests_.push_back({generation, row, size, itemAt(row)});
            requests_.back().cacheOnly = scrollingFast && visibleRows_.count(row);
        }
    }
    ready_.notify_all();
}

std::vector<Thumbnail> ArtworkLoader::take(Generation generation, CoverKeys* changed) {
    std::scoped_lock lock(mutex_);
    if (generation != generation_) return {};
    if (changed) changed->swap(changedCovers_);
    changedCovers_.clear();
    for (const auto& thumbnail : complete_) {
        startedRows_.erase(thumbnail.row);
        visibleRows_.erase(thumbnail.row);
    }
    if (!complete_.empty() && visibleRows_.empty()) ready_.notify_all();
    return std::exchange(complete_, {});
}

void ArtworkLoader::requestTrack(Id key, bool priority) {
    {
        std::scoped_lock lock(mutex_);
        if (stopping_ || !key) return;
        if (pendingTracks_.count(key)) {
            if (!priority) return;
            auto queued = std::find_if(tracks_.begin(), tracks_.end(),
                [key](const TrackRequest& request) { return request.key == key; });
            if (queued == tracks_.end()) {
                auto prefetch = prefetchingTracks_.find(key);
                if (prefetch != prefetchingTracks_.end()) prefetch->second = true;
                return;
            }
            tracks_.erase(queued);
        } else {
            if (tracks_.size() >= 64) {
                if (!priority) return;
                pendingTracks_.erase(tracks_.back().key);
                tracks_.pop_back();
                trackCoverReady_.notify_all();
            }
            pendingTracks_.emplace(key, false);
        }
        if (priority) tracks_.push_front({key, true});
        else tracks_.push_back({key, false});
    }
    ready_.notify_one();
}

std::string ArtworkLoader::trackArtwork(const Track& track) {
    auto readCover = [&] {
        auto cached = store_.artwork(track.server, songArtwork(track));
        if (cached.data.empty() && !track.albumId.empty())
            cached = store_.artwork(track.server, albumArtwork(store_, track));
        return cached;
    };
    auto cached = readCover();
    if ((cached.canReuseFor(playbackCoverSize) && !metadataCheckDue(cached.nextCheckMs, nowMs())) ||
        !store_.networkAvailable(track.server)) return std::move(cached.data);
    requestTrack(track.key, true);
    // WACUP's artwork worker can use the pending download on its first lookup.
    // Keep UI-thread requests and lower-resolution cache hits immediate.
    if (cached.data.empty() && GetCurrentThreadId() != GetWindowThreadProcessId(player_, nullptr)) {
        std::unique_lock lock(mutex_);
        trackCoverReady_.wait_for(lock, playbackCoverWait, [&] {
            auto trackRequest = pendingTracks_.find(track.key);
            return stopping_ || trackRequest == pendingTracks_.end() || trackRequest->second;
        });
        lock.unlock();
        cached = readCover();
    }
    return std::move(cached.data);
}

void ArtworkLoader::notifyPlayer(UINT message, Id key) {
    const auto bits = static_cast<std::uint64_t>(key);
    if (message) PostMessageW(player_, message, static_cast<DWORD>(bits), static_cast<LPARAM>(bits >> 32));
}

void ArtworkLoader::stageCover(const Track& track, bool changed) {
    try {
        if (store_.stageCover(track, songArtwork(track), albumArtwork(store_, track)) || changed)
            notifyPlayer(coverReadyMessage, track.key);
    } catch (const std::exception&) {
        // A cover write failure must not interrupt playback or enqueueing.
    }
}

void ArtworkLoader::loadTrack(Id key, bool requested, IWICImagingFactory* factory) {
    auto track = store_.track(key);
    if (!track.key || !store_.networkAvailable(track.server)) return;
    try {
        auto item = songArtwork(track);
        std::int64_t nextCheckMs;
        auto data = loadArtwork(store_, http_, factory, services_, track.server, item, playbackCoverSize, nextCheckMs);
        if (data.empty() && !track.albumId.empty()) {
            item = albumArtwork(store_, track);
            data = loadArtwork(store_, http_, factory, services_, track.server, item, playbackCoverSize, nextCheckMs);
        }
        if (!data.empty()) {
            stageCover(track);
            if (requested && metadataCheckDue(nextCheckMs, nowMs())) {
                item.target.server = track.server;
                std::scoped_lock lock(mutex_);
                rechecks_.push_back({0, -1, playbackCoverSize, std::move(item), key});
                ready_.notify_one();
            }
        }
    } catch (const std::exception&) {}
    {
        std::scoped_lock lock(mutex_);
        pendingTracks_.at(key) = true;
    }
    trackCoverReady_.notify_all();
    if (store_.networkAvailable(track.server)) {
        const auto retryAt = store_.claimLyricsCheck(key, requested);
        if (!retryAt) return;
        try {
            auto account = store_.server(track.server);
            auto lyrics = http_.connect(account)->lyrics(track);
            if (store_.saveLyrics(account, key, retryAt, lyrics)) notifyPlayer(lyricsReadyMessage, key);
        } catch (const ConnectionError&) {
            store_.connectionFailed(track.server);
            store_.retryMissingLyricsAfterReconnect(key, retryAt);
        } catch (const std::exception&) {}
    }
}

void ArtworkLoader::refreshCover(const Request& request, IWICImagingFactory* factory) {
    const auto& item = request.item;
    const auto server = item.target.server;
    if ((localLocation(item.target) && item.coverId.empty()) || !store_.networkAvailable(server)) return;
    auto account = store_.server(server);
    auto claim = store_.claimCoverRecheck(account, item);
    if (!claim) return;
    // Ask for the best cached resolution even when a small tile triggered the check.
    const int size = std::max({request.size, claim->requestedEdgePx, claim->cachedEdgePx});
    std::string data;
    try { data = http_.connect(account)->cover(item, size); }
    catch (const ConnectionError&) { store_.connectionFailed(server); return; }
    if (!artworkExtension(data)) return;
    auto edge = coverLongestEdgePx(factory, services_, data);
    if (!edge || (!*edge && claim->cachedEdgePx)) return;
    if (store_.saveArtwork(server, item, size, *edge, std::move(data), &*claim).empty()) return;

    const auto key = artworkKey(item);
    {
        std::scoped_lock lock(mutex_);
        if (view_ && !stopping_) {
            ++coverRevision_;
            changedCovers_.emplace(server, key);
            if (!request.artistTile.empty()) changedCovers_.emplace(server, request.artistTile);
            PostMessageW(view_, readyMessage, 0, 0);
        }
    }
    if (request.track) {
        auto track = store_.track(request.track);
        if (track.key) stageCover(track, true);
    }
    const auto active = store_.activeCoverTrack();
    if (active.key && active.key != request.track && active.server == server &&
        (artworkKey(songArtwork(active)) == key || artworkKey(albumArtwork(store_, active)) == key))
        stageCover(active, true);
}

void ArtworkLoader::loadArtist(const Request& request, IWICImagingFactory* factory, Thumbnail& thumbnail,
                               std::vector<Request>& rechecks) {
    const auto& artist = request.item;
    const auto server = artist.target.server;
    auto albums = store_.browseList(server, artist.target, {}).items;
    auto bytesFor = [&](LibraryItem item) -> std::string {
        item.target.server = server;
        std::int64_t due = 0;
        try {
            auto bytes = loadArtwork(store_, http_, factory, services_, server, item, request.size, due, request.cacheOnly);
            if (!bytes.empty()) {
                if (metadataCheckDue(due, nowMs())) {
                    rechecks.push_back({request.generation, request.row, request.size, item, 0, thumbnail.cover.second});
                    due = nowMs() + metadataRetryInterval.count();
                }
                thumbnail.nextCheckMs = std::min(thumbnail.nextCheckMs, due);
            }
            return bytes;
        } catch (const Error&) { return {}; }
    };
    thumbnail.nextCheckMs = nowMs() + metadataRecheckInterval.count();
    if (!artist.coverId.empty() && std::none_of(albums.begin(), albums.end(), [&](const LibraryItem& album) {
            return album.coverId == artist.coverId;
        })) {
        auto bytes = bytesFor(artist);
        thumbnail.pixels = decode(factory, bytes, request.size);
        if (!thumbnail.pixels.empty()) return;
    }
    if (!request.cacheOnly && albums.empty() && !localLocation(artist.target) && store_.networkAvailable(server))
        albums = http_.connect(store_.server(server))->browse(artist.target, {}, 0).items;
    const int edge = request.size;
    const int gutter = std::max(2, edge / 40);
    const int sleeve = std::max(1, (edge - 3 * gutter) / 2);
    std::set<std::string> seen;
    std::vector<std::vector<std::uint32_t>> covers;
    std::string firstCover;
    for (const auto& album : albums) {
        if (album.target.kind != BrowseKind::albumTracks || !seen.insert(artworkKey(album)).second) continue;
        auto bytes = bytesFor(album);
        auto pixels = decode(factory, bytes, sleeve);
        if (pixels.empty() || std::find(covers.begin(), covers.end(), pixels) != covers.end()) continue;
        if (covers.empty()) firstCover = std::move(bytes);
        covers.push_back(std::move(pixels));
        if (covers.size() == 4) break;
    }
    if (covers.empty()) return;
    if (covers.size() == 1) {
        thumbnail.pixels = decode(factory, firstCover, edge);
        return;
    }
    thumbnail.pixels.resize(edge * edge);
    const int rows = covers.size() == 2 ? 1 : 2;
    const int top = (edge - rows * sleeve - (rows - 1) * gutter) / 2;
    for (int i = 0; i < static_cast<int>(covers.size()); ++i) {
        const bool centered = i == 2 && covers.size() == 3;
        const int left = centered ? (edge - sleeve) / 2 :
            (edge - 2 * sleeve - gutter) / 2 + (i % 2) * (sleeve + gutter);
        const int y = top + (i / 2) * (sleeve + gutter);
        for (int row = 0; row < sleeve; ++row)
            std::copy_n(covers[i].data() + row * sleeve, sleeve,
                        thumbnail.pixels.data() + (y + row) * edge + left);
    }
}

bool ArtworkLoader::workAvailable() const {
    if (!tracks_.empty() && tracks_.front().priority) return true;
    if (!requests_.empty() && visibleRows_.count(requests_.front().row)) return true;
    return backgroundLoads_ < maxBackgroundLoads &&
           (!requests_.empty() || (visibleRows_.empty() && (!tracks_.empty() || !rechecks_.empty())));
}

void ArtworkLoader::load() {
    ComApartment apartment;
    ComPtr<IWICImagingFactory> factory;
    if (apartment) CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
        IID_PPV_ARGS(factory.GetAddressOf()));
    for (;;) {
        Request request;
        Id track = 0;
        bool background;
        bool recheck = false;
        std::uint64_t coverRevision = 0;
        {
            std::unique_lock lock(mutex_);
            ready_.wait(lock, [this] { return stopping_ || workAvailable(); });
            if (stopping_) return;
            if (!tracks_.empty() && (tracks_.front().priority || requests_.empty())) {
                track = tracks_.front().key;
                background = !tracks_.front().priority;
                if (background) prefetchingTracks_.emplace(track, false);
                tracks_.pop_front();
            } else if (!requests_.empty()) {
                request = std::move(requests_.front());
                requests_.pop_front();
                startedRows_.insert(request.row);
                coverRevision = coverRevision_;
                background = !visibleRows_.count(request.row);
            } else {
                request = std::move(rechecks_.front());
                rechecks_.pop_front();
                recheck = background = true;
            }
            if (background) ++backgroundLoads_;
        }
        if (track) {
            try { loadTrack(track, !background, factory.Get()); } catch (const std::exception&) {}
            std::scoped_lock lock(mutex_);
            auto prefetch = prefetchingTracks_.find(track);
            if (prefetch != prefetchingTracks_.end() && prefetch->second) {
                tracks_.push_front({track, true});
                ready_.notify_one();
            } else {
                pendingTracks_.erase(track);
                trackCoverReady_.notify_all();
            }
            if (prefetch != prefetchingTracks_.end()) prefetchingTracks_.erase(prefetch);
        } else if (recheck) {
            try { refreshCover(request, factory.Get()); } catch (const std::exception&) {}
        } else {
            if (background && meteredInternet()) {
                std::scoped_lock lock(mutex_);
                if (generation_ != request.generation || !visibleRows_.count(request.row)) {
                    if (generation_ == request.generation) {
                        startedRows_.erase(request.row);
                        requests_.erase(std::remove_if(requests_.begin(), requests_.end(),
                            [this](const Request& queued) { return !visibleRows_.count(queued.row); }), requests_.end());
                    }
                    --backgroundLoads_;
                    ready_.notify_all();
                    continue;
                }
            }
            const Id server = request.item.target.server;
            Thumbnail thumbnail{request.row, {}, {server, artworkKey(request.item)}};
            thumbnail.cacheOnly = request.cacheOnly;
            bool hasData = false;
            std::vector<Request> artistRechecks;
            try {
                if (factory && request.item.target.kind == BrowseKind::artistAlbums)
                    loadArtist(request, factory.Get(), thumbnail, artistRechecks);
                else if (factory) {
                    auto bytes = loadArtwork(store_, http_, factory.Get(), services_, server, request.item, request.size,
                                             thumbnail.nextCheckMs, request.cacheOnly);
                    hasData = !bytes.empty();
                    thumbnail.pixels = decode(factory.Get(), bytes, request.size);
                }
            } catch (const std::exception&) {
                // A missing or unreachable cover still leaves a usable tile.
            }
            std::scoped_lock lock(mutex_);
            if (!stopping_ && view_ && generation_ == request.generation) {
                if (coverRevision != coverRevision_) {
                    // A refresh finished during this read. Collect current pixels before publishing the tile.
                    startedRows_.erase(request.row);
                    if (visibleRows_.count(request.row)) requests_.push_front(std::move(request));
                    else requests_.push_back(std::move(request));
                    ready_.notify_one();
                } else {
                    if (!request.cacheOnly && visibleRows_.count(request.row))
                        for (auto& check : artistRechecks) rechecks_.push_back(std::move(check));
                    const auto now = nowMs();
                    if (!request.cacheOnly && hasData && visibleRows_.count(request.row) && metadataCheckDue(thumbnail.nextCheckMs, now)) {
                        rechecks_.push_back(std::move(request));
                        thumbnail.nextCheckMs = now + metadataRetryInterval.count();
                    }
                    complete_.push_back(std::move(thumbnail));
                    PostMessageW(view_, readyMessage, 0, 0);
                }
            }
        }
        if (background) {
            std::scoped_lock lock(mutex_);
            --backgroundLoads_;
            ready_.notify_one();
        }
    }
}

HBITMAP tintedResourceIcon(HINSTANCE module, int resource, int edgePx, COLORREF ink) {
    const auto png = FindResourceW(module, MAKEINTRESOURCEW(resource), RT_RCDATA);
    if (!png) return nullptr;
    const auto data = static_cast<const char*>(LockResource(LoadResource(module, png)));
    if (!data) return nullptr;
    std::string bytes(data, SizeofResource(module, png));
    ComApartment apartment;
    ComPtr<IWICImagingFactory> factory;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(&factory)))) return nullptr;
    auto pixels = decode(factory.Get(), bytes, edgePx);
    for (auto& pixel : pixels) {
        const auto alpha = pixel >> 24;
        auto channel = [alpha](BYTE value) { return (alpha * value + 127) / 255; };
        pixel = (alpha << 24) | (channel(GetRValue(ink)) << 16) |
                (channel(GetGValue(ink)) << 8) | channel(GetBValue(ink));
    }
    return thumbnailBitmap(edgePx, pixels);
}

HBITMAP thumbnailBitmap(int size, const std::vector<std::uint32_t>& pixels) {
    if (pixels.size() != static_cast<std::size_t>(size) * size) return nullptr;
    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(info.bmiHeader);
    info.bmiHeader.biWidth = size;
    info.bmiHeader.biHeight = -size;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;
    void* data = nullptr;
    auto bitmap = CreateDIBSection(nullptr, &info, DIB_RGB_COLORS, &data, nullptr, 0);
    if (bitmap) std::copy(pixels.begin(), pixels.end(), static_cast<std::uint32_t*>(data));
    return bitmap;
}

} // namespace tangerine
