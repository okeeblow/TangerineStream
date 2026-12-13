#pragma once

#include "scene.hpp"
#include "haze.hpp"
#include "exhaust.hpp"

namespace tangerine::credits {

class Flight {
public:
    static constexpr int width = Haze::width, height = Haze::height;
    Flight();
    void draw(Pixels& output, double seconds, bool showCredits);

private:
    Haze sky;
    Haze::Frame frame{};
    std::array<float, width*height> depth{};
    std::array<std::uint8_t, 768> palette{};
    std::array<Material, 8> hull;
    Object ship{nullptr, plObjDelete};
    Camera camera{nullptr, plCamDelete};
    Exhaust exhaust;
    ExhaustAudio engines;
};

} // namespace tangerine::credits
