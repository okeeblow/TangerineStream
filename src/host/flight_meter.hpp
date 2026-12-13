#pragma once

#include <windows.h>

namespace tangerine {
namespace credits { struct Music; }

// The host owns the analyzer and its callbacks. Only sample on the player UI thread.
class FlightMeter {
public:
    explicit FlightMeter(HWND player) : player_(player) {}
    FlightMeter(const FlightMeter&) = delete;
    FlightMeter& operator=(const FlightMeter&) = delete;
    ~FlightMeter() { stop(); }

    credits::Music sample();
    void stop();

private:
    HWND player_;
    bool active_ = false;
    void (__cdecl *request_)(int) = nullptr;
    char* (__cdecl *spectrum_)(char*) = nullptr;
    char* (__cdecl *legacySpectrum_)() = nullptr;
    int (__cdecl *vu_)(int) = nullptr;
};
}
