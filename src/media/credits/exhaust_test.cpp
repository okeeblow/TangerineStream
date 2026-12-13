#include "exhaust.hpp"

#include <algorithm>
#include <array>
#include <cstdio>

namespace {
constexpr int width = 224, height = 160;
struct Point { double x, y, z; };
using Frame = std::array<std::uint8_t, width*height>;
class Fixture {
public:
    Frame frame{};
    std::array<float, width*height> depth{};
    tangerine::credits::Exhaust exhaust;
    tangerine::credits::ExhaustAudio audio;
    pl_Cam* camera = plCamCreate(width,height,1,90,frame.data(),depth.data());

    ~Fixture() { plCamDelete(camera); }

    void draw(double time, double gain, bool rear = false) {
        frame.fill(0);
        exhaust.draw(camera, time, gain, audio, [rear](double x,double y,double z) {
            return rear ? Point{x,y,z+10} : Point{.73*x+.68*(z+3.),y,9+.73*(z+3.)-.68*x};
        });
    }
};
}

int main() {
    static Fixture scene;
    std::array<std::uint8_t,768> palette{};
    // A small RGB cube lets the test distinguish a warmer rim from a brighter one.
    for (int i = 0; i < 256; ++i) {
        palette[3*i] = ((i >> 5) & 7) * 255 / 7;
        palette[3*i+1] = ((i >> 2) & 7) * 255 / 7;
        palette[3*i+2] = (i & 3) * 255 / 3;
    }
    if (!scene.camera || !scene.exhaust.prepare(palette.data())) return 1;
    scene.camera->Sort = 0;
    scene.draw(0,1);
    Frame first = scene.frame;
    scene.draw(.47,1);
    auto lit = std::count_if(first.begin(),first.end(),[](auto p){return p!=0;});
    if (lit < 200 || scene.frame == first || scene.camera->Sort != 0) {
        std::fputs("Exhaust must draw visible moving texture and restore sorting.\n",stderr);
        return 1;
    }
    // Looking straight through the open center engine sees the original sky.
    scene.draw(0,1,true);
    const int cy = scene.camera->CenterY - int(width*.48/(10.-2.19));
    if (scene.frame[cy*width + scene.camera->CenterX]) {
        std::fputs("A cap filled the center exhaust opening.\n",stderr);
        return 1;
    }
    if (!std::all_of(scene.depth.begin(),scene.depth.end(),[](float z){return z==0;})) {
        std::fputs("The translucent plumes wrote opaque depth.\n",stderr);
        return 1;
    }
    scene.depth.fill(2);
    scene.draw(0,1);
    if (scene.frame != Frame{}) {
        std::fputs("Plumes showed through an opaque foreground.\n",stderr);
        return 1;
    }
    scene.depth.fill(0);
    scene.draw(0,0);
    if (scene.frame != Frame{}) return 1;

    scene.audio.advance(0., 1., .12);
    scene.draw(0, 1);
    auto warmth = [&](const Frame& image) {
        int sum = 0;
        for (auto pixel : image) sum += palette[3*pixel] - palette[3*pixel+2];
        return sum;
    };
    if (scene.audio.thrust() != 0. || warmth(scene.frame) <= warmth(first)) {
        std::fputs("Treble should warm the rim independently of plume length.\n", stderr);
        return 1;
    }
    scene.audio = {};
    scene.audio.advance(1., 0., .06);
    const double kick = scene.audio.thrust();
    scene.draw(0, 1);
    auto leftEdge = [](const Frame& image) {
        int left = width;
        for (int i = 0; i < width*height; ++i)
            if (image[i]) left = std::min(left, i % width);
        return left;
    };
    if (leftEdge(scene.frame) >= leftEdge(first)-10 || scene.audio.rimHeat() != 0.) {
        std::fputs("A bass attack should extend the visible plume.\n", stderr);
        return 1;
    }
    scene.audio.advance(1., 0., 3.);
    if (scene.audio.thrust() >= kick || scene.audio.thrust() < .5) return 1;
    scene.audio.advance(0., 0., 3.);
    scene.draw(0, 1);
    if (scene.frame != first) {
        std::fputs("The exhaust should settle back to idle in silence.\n", stderr);
        return 1;
    }
    return 0;
}
