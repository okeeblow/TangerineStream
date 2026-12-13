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

bool spinning(const Pixels& before, const Pixels& after, int center) {
    int changes = 0;
    for (int y = 225; y < 302; ++y)
        for (int x = center-37; x < center+37; ++x) {
            int i = y*Flight::width+x;
            if (before[i] != after[i]) ++changes;
        }
    return changes > 300;
}

// In one second the stars in the clear part of the windscreen should
// drift a few pixels left on the same scanline, with no banking or zoom.
void checkDrift(const Pixels& before, const Pixels& after) {
    int stars = 0, left = 0, right = 0;
    auto bright = [](unsigned pixel) { return (pixel>>16)>48; };
    for (int y = 55; y < 157; ++y) {
        for (int x = 120; x < 600; ++x) {
            int i = y*Flight::width+x;
            if (!bright(before[i]) || bright(before[i-1])) continue;
            ++stars;
            for (int d = 1; d <= 7; ++d) {
                if (bright(after[i-d])) { ++left; break; }
                if (bright(after[i])) break;
                if (bright(after[i+d])) { ++right; break; }
            }
        }
    }
    require(stars > 20 && left > stars/2 && right < stars/10, "Expected gentle leftward drift.");
}

int captionLines(const Pixels& image, int left, int top) {
    int lines = 0;
    bool ink = false;
    for (int y = top; y < top+34; ++y) {
        auto row = image.begin()+y*Flight::width+left;
        // Ignore stars and the occasional descender below a line of type.
        bool letters = std::count_if(row,row+152,[](unsigned p){ return (p>>16)>140; })>20;
        if (!ink && letters) ++lines;
        ink = letters;
    }
    return lines;
}
}

int main() {
    auto flight = std::make_unique<Flight>();
    Pixels image, before;
    auto draw = [&](Music input, int frames, bool cockpit = true) {
        for (int i = 0; i < frames; ++i) flight->draw(image, .1, input, true, cockpit);
    };
    flight->draw(image,0,{},true,true);
    require(captionLines(image,284,15)==2, "Credits did not start with the two-line attribution.");
    require(meter(image,119)<0 && meter(image,601)<0, "The first frame must show both green cubes.");
    before = image;
    draw({false,1,1,1,1},10);
    require(meter(image,119)<0 && meter(image,601)<0, "Stale samples drove the idle meters.");
    require(spinning(before,image,119) && spinning(before,image,601), "The idle cubes froze.");
    checkDrift(before,image);

    draw({true, .6, .2, 1, 0},19);
    require(meter(image,119)>0 && meter(image,601)<0, "Expected a loud left and quiet right channel.");
    draw({true, .6, .2, 0, 1},3);
    require(meter(image,119)<0 && meter(image,601)>0, "The meters did not follow a stereo pan.");
    draw({},13);
    before = image;
    draw({},10);
    checkDrift(before,image);
    require(spinning(before,image,119) && spinning(before,image,601), "The cubes froze after pause.");
    require(captionLines(image,284,15)==1, "The website did not replace the credit while paused.");
    flight->draw(image,0,{},false,true);
    require(!captionLines(image,284,15), "Hiding the credit left the website visible.");
    draw({},26,false);
    auto engine = [](unsigned p) { return (p>>16)>110 && ((p>>8)&255)<60 && (p&255)<40; };
    require(std::count_if(image.begin(),image.end(),engine)>100, "The camera could not leave the cockpit.");
    draw({true},19,false);
    before = image;
    draw({true},2,false);
    require(captionLines(image,22,Flight::height-53)==2, "The two-line attribution did not return.");
    auto hull = [](unsigned p) { return (p>>16)>60 && ((p>>8)&255)>80 && (p&255)>70; };
    require(std::count_if(before.begin(),before.end(),hull)>500 &&
            !std::equal(before.begin()+Flight::width*110,before.begin()+Flight::width*260,
                        image.begin()+Flight::width*110),
            "A player without spectrum data lost the chase camera.");
}
