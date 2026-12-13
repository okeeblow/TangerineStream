#pragma once

#include <plush/plush.h>
#include <array>
#include <cmath>
#include <cstdint>

namespace tangerine::credits {

struct EngineOutlet {
    double x, y, z, radius;
};

inline constexpr std::array<EngineOutlet, 3> engineOutlets{{
    {-.96, -.12, -2.04, .56}, {.96, -.12, -2.04, .56}, {0, .48, -2.09, .62}
}};

class ExhaustAudio {
public:
    // Feed the normalized spectrum bands once per animation tick, even in the cockpit.
    void advance(double bass, double treble, double elapsedSeconds);
    double thrust() const;
    double rimHeat() const { return highEnvelope; }

private:
    double lowEnvelope = 0.;
    double lowAverage = 0.;
    double highEnvelope = 0.;
};

class Exhaust {
public:
    Exhaust() = default;
    Exhaust(const Exhaust&) = delete;
    Exhaust& operator=(const Exhaust&) = delete;
    ~Exhaust() { plObjDelete(object); }

    // Call after setting the scene palette, including the eleven exhaust colors.
    bool prepare(const std::uint8_t* rgb);
    static void setColors(void (*color)(int, int, int, int));

    template<class ToCamera>
    void draw(pl_Cam* camera, double seconds, double visibility, const ExhaustAudio& audio, ToCamera toCamera) {
        if (!object || visibility <= 0.) return;
        const double thrust = audio.thrust();
        const double lengthInRadii = (1.85 + 3.6 * thrust) / 3.;
        updateTexture(seconds, visibility * (.71 + .29 * thrust), audio.rimHeat());
        std::size_t vertex = 0;
        for (const auto& outlet : engineOutlets) {
            const double throat = outlet.z - .10;
            const double ringZ[] = {throat, throat - outlet.radius * lengthInRadii};
            for (int j = 0; j < segments * 2; ++j, ++vertex) {
                const auto& p = positions[vertex];
                auto v = toCamera(p.x, p.y, ringZ[j % 2]);
                auto& target = object->Model->Vertices[vertex];
                target.x = static_cast<float>(v.x);
                target.y = static_cast<float>(v.y);
                target.z = static_cast<float>(v.z);
            }
        }
        // Opaque ship depth is already available. Draw both sides back to front.
        auto sort = camera->Sort;
        camera->Sort = 1;
        plRenderBegin(camera);
        plRenderObj(object);
        plRenderEnd();
        camera->Sort = sort;
    }

private:
    static constexpr int segments = 16;
    static constexpr int textureSize = 64;
    static constexpr int levels = 16;
    static constexpr int rimTint = 3;
    static constexpr int rimShades = 8;
    struct Point { double x, y; };
    struct Material : pl_Mat {
        std::array<std::uint8_t, textureSize * textureSize> texels;
        std::array<std::array<std::uint8_t, 256>, levels * (rimTint + rimShades)> blend;
        std::array<std::uint8_t, levels * (rimTint + 1)> gained;
    };
    Material material{};
    pl_Obj* object = nullptr;
    std::array<Point, engineOutlets.size() * 2 * segments> positions{};

    void buildStrips(pl_Mdl* mesh);
    void bakeTexture();
    void buildBlendTable(const std::uint8_t* palette);
    void updateTexture(double seconds, double intensity, double rimHeat);
    static void drawFace(pl_Cam* camera, pl_Face* face);
};

} // namespace tangerine::credits
