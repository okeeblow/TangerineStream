#include "haze.hpp"

#include <algorithm>
#include <cstdio>

int main() {
    using tangerine::credits::Haze;
    static Haze haze;
    static Haze::Frame resting, moving;
    Haze::Palette quiet, lit;
    haze.prepare();
    haze.draw(resting, quiet, 0, 0, 0);

    // Sample the full motion cycle and both image borders.
    for (int i = 0; i < 48; ++i) {
        moving.fill(255);
        haze.draw(moving, lit, 1, 1, i * .37);
        auto bounds = std::minmax_element(moving.begin(), moving.end());
        if (*bounds.first < Haze::firstColor || *bounds.second >= Haze::firstColor + lit.size()
            || moving == resting) {
            std::fputs("The moving haze must fill the frame with sky colors.\n", stderr);
            return 1;
        }
    }
    haze.draw(moving, lit, 1, 0, 0);
    if (lit.back().red <= quiet.back().red || lit.front().red != quiet.front().red) {
        std::fputs("Bass should warm the cloud core while the dark sky stays dark.\n", stderr);
        return 1;
    }
    haze.draw(moving, lit, 0, 1, 0);
    if (lit.back().blue <= quiet.back().blue || lit.back().green <= quiet.back().green) {
        std::fputs("Treble should light the cloud in blue and green.\n", stderr);
        return 1;
    }
    haze.draw(moving, lit, 0, 0, 27.);
    if (moving != resting || !std::equal(lit.begin(), lit.end(), quiet.begin(),
        [](const auto& a, const auto& b) {
            return a.red == b.red && a.green == b.green && a.blue == b.blue;
        })) {
        std::fputs("Silence should restore the resting cloud and its palette.\n", stderr);
        return 1;
    }
    return 0;
}
