#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>

namespace tangerine::credits {

class Haze {
public:
    static constexpr int width = 480;
    static constexpr int height = 360;
    static constexpr int firstColor = 1;
    struct Color { std::uint8_t red, green, blue; };
    using Palette = std::array<Color, 31>;
    using Frame = std::array<std::uint8_t, width * height>;

    // Bake the cloud and its fine filaments when the scene opens.
    void prepare() {
        makePalette(restingPalette, 0., 0., 0.);
        std::uint32_t grain = 19097;
        for (int y = 0; y < height; ++y) {
            rowWaves[y] = {std::sin(y * .014), std::cos(y * .014),
                           std::sin(y * .032), std::cos(y * .032)};
            double v = double(y) / height;
            for (int x = -margin; x < width + margin; ++x) {
                double u = double(x) / width;
                double ridge = v - .59 + .26*u + .095*std::sin(8*u + 1.8*v)
                             + .038*std::sin(22*u - 8*v);
                double cloud = std::exp(-48*ridge*ridge) * (.42 + .24*std::sin(11*u + 5*v)
                             + .16*std::cos(27*u - 9*v) + .07*std::sin(54*u + 15*v));
                double filament = ridge + .055 + .028*std::sin(16*u - 3*v);
                cloud += .20 * std::exp(-1800*filament*filament);
                grain = 1664525u*grain + 1013904223u;
                double dither = (grain >> 24) / 256.;
                texture[y * stride + x + margin] = static_cast<std::uint8_t>(
                    std::clamp(int(1 + 30*cloud + dither), 1, 31));
            }
        }
    }

    // The bands are attack/release envelopes in [0,1]. Drift follows the music clock.
    void draw(Frame& frame, Palette& palette, double bass, double treble, double drift) const {
        bass = std::clamp(bass, 0., 1.);
        treble = std::clamp(treble, 0., 1.);
        if (bass == 0 && treble == 0) {
            for (int y = 0; y < height; ++y)
                std::memcpy(frame.data() + y*width, texture.data() + y*stride + margin, width);
            palette = restingPalette;
            return;
        }
        double slow = drift * .72, fast = drift * 1.13;
        double sinSlow = std::sin(slow), cosSlow = std::cos(slow);
        double sweepSin = 9*bass*sinSlow, sweepCos = 9*bass*cosSlow;
        double curlSin = (3*bass + 1.5*treble) * std::sin(fast);
        double curlCos = (3*bass + 1.5*treble) * std::cos(fast);
        for (int y = 0; y < height; ++y) {
            const auto& wave = rowWaves[y];
            // The padded texture covers the full displacement at either edge.
            int dx = int(std::round(wave.sinBroad*sweepCos + wave.cosBroad*sweepSin
                                   + wave.sinFine*curlCos - wave.cosFine*curlSin));
            int dy = int(std::round(3*bass*(wave.cosBroad*cosSlow - wave.sinBroad*sinSlow)));
            int sourceY = std::clamp(y + dy, 0, height - 1);
            std::memcpy(frame.data() + y*width, texture.data() + sourceY*stride + margin + dx, width);
        }

        makePalette(palette, bass, treble, slow);
    }

private:
    static void makePalette(Palette& palette, double bass, double treble, double phase) {
        for (int i = 0; i < int(palette.size()); ++i) {
            double density = double(i) / (palette.size() - 1);
            double core = density*density;
            double crest = .5 + .5*std::sin(7*density - phase);
            double warmth = bass * core * (.55 + .45*crest);
            double rim = treble * density * (1 - .55*density);
            palette[i] = {
                static_cast<std::uint8_t>(2 + 39*core + 100*warmth + 12*rim),
                static_cast<std::uint8_t>(3 + 25*density + 19*warmth + 78*rim),
                static_cast<std::uint8_t>(12 + 78*density + 35*warmth + 80*rim)
            };
        }
    }

    static constexpr int margin = 16;
    static constexpr int stride = width + 2*margin;
    struct RowWave { double sinBroad, cosBroad, sinFine, cosFine; };
    std::array<RowWave, height> rowWaves;
    std::array<std::uint8_t, stride * height> texture;
    Palette restingPalette;
};

} // namespace tangerine::credits
