#include "flight.hpp"

#include <cstdio>
#include <cstdlib>

using namespace tangerine::credits;

namespace {
void require(bool ok, const char* message) {
    if (!ok) {
        std::fprintf(stderr, "%s\n", message);
        std::exit(1);
    }
}

// Sample the instrument faces, not the bezel or its reflections.
int meter(const Pixels& pixels, int center) {
    int redMinusGreen = 0;
    for (int y = 247; y <= 281; ++y) {
        for (int x = center-17; x <= center+17; ++x) {
            auto p = pixels[y*Flight::width+x];
            redMinusGreen += int(p>>16) - int((p>>8)&255);
        }
    }
    return redMinusGreen;
}
}

int main() {
    auto flight = std::make_unique<Flight>();
    Pixels image, before;
    auto draw = [&](Music input, int frames, bool cockpit = false) {
        for (int i = 0; i < frames; ++i) flight->draw(image, .1, input, true, cockpit);
    };
    draw({},1);
    before = image;
    draw({false,1,1,1,1},3);
    require(flight->atRest() && before == image, "Stale samples launched a stopped ship.");

    draw({true},19);
    require(!flight->atRest() && before != image, "Playback did not launch the ship.");
    before = image;
    draw({true},1);
    require(before != image, "A player without spectrum data lost the chase camera.");
    draw({},13);
    before = image;
    draw({},1);
    require(flight->atRest() && before == image, "The ship did not settle after pausing.");

    draw({true, .6, .2, 1, 0},26,true);
    require(meter(image,119)>0 && meter(image,601)<0, "Expected a loud left and quiet right channel.");
    draw({true, .6, .2, 0, 1},3,true);
    require(meter(image,119)<0 && meter(image,601)>0, "The meters did not follow a stereo pan.");
    draw({},13,true);
    before = image;
    draw({},1,true);
    require(flight->atRest() && before == image, "The cockpit continued moving after stop.");
    draw({},26);
    require(flight->atRest() && before != image, "The stationary camera could not leave the cockpit.");
}
