#include "host/flight_meter.hpp"
#include "host/player_sdk.hpp"
#include "media/credits/flight.hpp"

#include <algorithm>
#include <cmath>

namespace tangerine {
namespace {
double band(const char* spectrum, int first, int end, double peak) {
    double sum = 0;
    for (int i = first; i < end; ++i) {
        int value = static_cast<unsigned char>(spectrum[i]);
        sum += value*value;
    }
    return std::min(1., std::sqrt(sum/(end-first))/peak);
}
}

credits::Music FlightMeter::sample() {
    if (SendMessageW(player_, WM_WA_IPC, 0, IPC_ISPLAYING) != 1) {
        stop();
        return {};
    }
    if (!active_) {
        active_ = true;
        if (SendMessageW(player_, WM_WA_IPC, 0, IPC_GETVERSION) < 0x5000)
            return {true};
        auto callback = [&](int command, int argument) {
            auto address = SendMessageW(player_, WM_WA_IPC, argument, command);
            // Unrecognized IPC calls can return sentinel values instead of nullptr.
            return address != -1 && static_cast<UINT_PTR>(address) > 1 ? address : 0;
        };
        spectrum_ = reinterpret_cast<decltype(spectrum_)>(callback(IPC_GETSADATAFUNC, 2));
        if (!spectrum_)
            legacySpectrum_ = reinterpret_cast<decltype(legacySpectrum_)>(callback(IPC_GETSADATAFUNC, 0));
        if (spectrum_ || legacySpectrum_)
            request_ = reinterpret_cast<decltype(request_)>(callback(IPC_GETSADATAFUNC, 1));
        if (request_) request_(1);
        vu_ = reinterpret_cast<decltype(vu_)>(callback(IPC_GETVUDATAFUNC, 0));
    }

    credits::Music music{true};
    int left = vu_ ? vu_(0) : -1;
    int right = vu_ ? vu_(1) : -1;
    music.left = std::clamp(left/255., 0., 1.);
    music.right = std::clamp(right/255., 0., 1.);
    // The first 75 bytes are the classic analyzer bands, followed by the scope.
    char buffer[75*2+8]{};
    const char* bins = spectrum_ ? spectrum_(buffer) : legacySpectrum_ ? legacySpectrum_() : nullptr;
    if (bins) {
        music.bass = band(bins, 0, 8, 13);
        music.treble = band(bins, 24, 69, 5);
        if (left < 0 || right < 0) music.left = music.right = band(bins, 0, 69, 9);
    } else {
        music.bass = music.treble = (music.left+music.right)*.5;
    }
    return music;
}

void FlightMeter::stop() {
    if (request_) request_(0);
    request_ = nullptr;
    legacySpectrum_ = nullptr;
    spectrum_ = nullptr;
    vu_ = nullptr;
    active_ = false;
}
} // namespace tangerine
