#pragma once

#include "scene.hpp"
#include "haze.hpp"
#include "exhaust.hpp"

namespace tangerine::credits {

struct Music {
    bool playing = false;
    double bass = 0, treble = 0;
    double left = 0, right = 0;
};

class Flight {
public:
    static constexpr int width = Haze::width, height = Haze::height;
    Flight();
    void draw(Pixels& output, double elapsedSeconds, Music music, bool showCredits, bool cockpit);
    bool atRest() const { return launch == 0 && (exterior == 0 || exterior == 1); }

private:
    void advance(double dt, Music music, bool cockpit);
    void drawStars(float* view);
    void prepareInstruments();
    void drawInstrument(int channel, int x, int y);
    void buildConsole();
    void drawCockpit(Pixels& output, double visibility, double bank);
    Pixels console, canopy;
    double launch = 0, exterior = 1;
    double clock = 0, travel = 0, speed = 0, drift = 0;
    double bass = 0, treble = 0;
    double meters[2]{};
    Haze sky;
    Haze::Frame frame{};
    std::array<float, width*height> depth{};
    std::array<std::uint8_t, 768> palette{};
    std::array<Material, 8> hull;
    std::array<Material, 32> instrumentColors;
    Object indicator{nullptr, plObjDelete};
    Object ship{nullptr, plObjDelete};
    Camera camera{nullptr, plCamDelete};
    Exhaust exhaust;
    ExhaustAudio engines;
};

} // namespace tangerine::credits
