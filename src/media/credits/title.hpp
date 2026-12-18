#pragma once

#include "scene.hpp"
#include <array>

namespace tangerine::credits {

enum class Effect { flare, sweep, twin };
constexpr Effect next(Effect effect) {
    return effect == Effect::flare ? Effect::sweep : effect == Effect::sweep ? Effect::twin : Effect::flare;
}

class Title {
public:
    static constexpr int width = 1024, height = 448;
    explicit Title(Pixels artwork);
    void draw(Pixels& frame, Effect effect, double seconds, float bass, float treble, int displayWidth);
    void drawLoop(Pixels& frame, double phase, int displayWidth);

private:
    void drawTitle(Pixels& frame, Effect effect, float t, float pulseAngle, float twinAngle, float drift,
                float bass, float treble, int displayWidth);
    static constexpr int rows = 284;
    struct Edge { float x, y, nx, ny; };
    struct Rim { std::uint8_t light, coverage, wall, fade; };
    Pixels art;
    std::vector<Edge> edges;
    std::vector<Rim> rim;
    std::vector<std::uint8_t> beam, light, noise;
    std::vector<float> depth;
    Object halo{nullptr, plObjDelete};
    Material emission{plMatCreate()};
    Camera camera{nullptr, plCamDelete};
    std::array<std::array<std::uint32_t, 256>, 3> palette{};

    void trace();
    void project(float x, float y, float spread, float time, float gain);
};

} // namespace tangerine::credits
