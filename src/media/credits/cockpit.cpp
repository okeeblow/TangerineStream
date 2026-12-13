#include "flight.hpp"
#include "vertex.hpp"

#include <algorithm>
#include <cmath>

namespace tangerine::credits {
namespace {

// Each face of the cube has a 5 x 5 grid of individually beveled tiles.
// Use the same topology all the way to the fully rounded shape.
constexpr int steps = 5;
using Tile = std::array<Vertex, 4>;
const auto tiles = [] {
    std::array<Tile, 6*steps*steps> grid{};
    int i = 0;
    for (int axis = 0; axis < 3; ++axis) {
        for (double side : {-1.,1.}) {
            auto point = [&](double u, double v) {
                if (axis == 0) return Vertex{side,u,v};
                if (axis == 1) return Vertex{u,side,v};
                return Vertex{u,v,side};
            };
            constexpr double step = 2./steps;
            for (int y = 0; y < steps; ++y) {
                for (int x = 0; x < steps; ++x) {
                    double u = x*step-1, v = y*step-1;
                    grid[i++] = {point(u,v),point(u+step,v),point(u+step,v+step),point(u,v+step)};
                }
            }
        }
    }
    return grid;
}();

int ramp(int channel) { return channel ? 224 : 48; }

struct Point { int x, y; };

void line(Haze::Frame& frame, Point a, Point b, int ink) {
    int dx = std::abs(b.x-a.x), dy = -std::abs(b.y-a.y), error = dx+dy;
    for (;;) {
        if (a.x >= 0 && a.x < Flight::width && a.y >= 0 && a.y < Flight::height)
            frame[a.y*Flight::width+a.x] = ink;
        if (a.x == b.x && a.y == b.y) break;
        int e = error*2;
        if (e >= dy) { error += dy; a.x += a.x < b.x ? 1 : -1; }
        if (e <= dx) { error += dx; a.y += a.y < b.y ? 1 : -1; }
    }
}

}

void Flight::prepareInstruments() {
    indicator = mesh(tiles.size()*8, tiles.size()*10);
    for (size_t i = 0; i < tiles.size(); ++i) {
        auto face = indicator->Model->Faces+i*10;
        auto vertex = indicator->Model->Vertices+i*8;
        auto triangle = [&](int a, int b, int c) {
            face->Vertices[0] = vertex+a;
            face->Vertices[1] = vertex+b;
            face->Vertices[2] = vertex+c;
            ++face;
        };
        triangle(4,5,6);
        triangle(4,6,7);
        for (int k = 0; k < 4; ++k) {
            int j = (k+1)%4;
            triangle(k,j,j+4);
            triangle(k,j+4,k+4);
        }
    }
    for (int i = 0; i < 32; ++i) {
        auto& material = instrumentColors[i];
        material.reset(plMatCreate());
        if (!material) throw std::bad_alloc();
        material->ShadeType = PL_SHADE_NONE;
        plMatInit(material.get());
        int color = ramp(i/16)+i%16;
        plMatMapToPal(material.get(), palette.data(), color, color);
    }
}

void Flight::drawInstrument(int channel, int cx, int cy) {
    double level = meters[channel];
    auto smooth = [](double x) { x = std::clamp(x,0.,1.); return x*x*(3-2*x); };
    double green = 1-smooth((level-.39)/.52), red = smooth((level-.07)/.53);
    for (int j = 0; j < 16; ++j) {
        double light = .17+.83*j/15;
        auto rgb = palette.data()+3*(ramp(channel)+j);
        rgb[0] = std::uint8_t((31+224*red)*light);
        rgb[1] = std::uint8_t((50+202*green)*light);
        rgb[2] = std::uint8_t((47+44*(1-level))*light);
    }

    double yaw = instrumentClock*.51+(channel ? -.53 : .53);
    double pitch = .38+.19*std::sin(instrumentClock*.38+channel), roll = channel ? -.11 : .11;
    auto transform = [&](Vertex p) {
        p = p*(1-level)+unit(p)*(1.39*level);
        double x = std::cos(yaw)*p.x+std::sin(yaw)*p.z;
        double z = -std::sin(yaw)*p.x+std::cos(yaw)*p.z;
        double y = std::cos(pitch)*p.y-std::sin(pitch)*z;
        z = std::sin(pitch)*p.y+std::cos(pitch)*z;
        return Vertex{x*std::cos(roll)-y*std::sin(roll), x*std::sin(roll)+y*std::cos(roll), z};
    };
    for (size_t i = 0; i < tiles.size(); ++i) {
        const auto& corners = tiles[i];
        Vertex center = (corners[0]+corners[2])*.5;
        Tile surface;
        for (int k = 0; k < 8; ++k) {
            Vertex v = transform(k<4 ? corners[k] : corners[k-4]*.91+center*.09);
            if (k < 4) surface[k] = v;
            auto& dst = indicator->Model->Vertices[i*8+k];
            dst.x = float(v.x);
            dst.y = float(v.y);
            dst.z = float(17.7-4.1*level+v.z);
        }
        auto normal = unit(cross(surface[1]-surface[0], surface[3]-surface[0]));
        if (dot(normal,surface[0]) < 0) normal = normal*(-1);
        double diffuse = std::max(0.,dot(normal,unit({-.55,.75,-.65})));
        double specular = std::pow(std::max(0.,dot(normal,unit({-.30,.39,-.87}))),12);
        int shade = std::clamp(int(4+9*diffuse+3*specular),2,15);
        for (int j = 0; j < 10; ++j) {
            int tone = j < 2 ? shade : std::max(1,shade-4);
            indicator->Model->Faces[i*10+j].Material = instrumentColors[channel*16+tone].get();
        }
    }
    camera->CenterX = cx;
    camera->CenterY = cy;
    render(camera.get(), indicator.get());
    camera->CenterX = width/2;
    camera->CenterY = height/2;
}

namespace {
// Four coverage samples in the high byte. The layer is already premultiplied.
void over(std::uint32_t& sky, std::uint32_t layer) {
    if (!layer) return;
    unsigned remaining = 4-(layer>>24);
    sky = (layer&0xffffff) + ((((sky&0xff00ff)*remaining)>>2)&0xff00ff)
                          + ((((sky&0x00ff00)*remaining)>>2)&0x00ff00);
}

// Grazing rays catch more of the curved windscreen. The forward and side
// panes have different normals, so the highlights break at each post.
void glass(Pixels& pixels, double visibility, double bank, int inset, int drop) {
    constexpr int width = Flight::width;
    static const auto intensity = [] {
        std::array<float,1024> table{};
        for (int i = 0; i < 1024; ++i) table[i] = float(std::exp(-i*i/16384.));
        return table;
    }();
    auto reflection = [](float d) { return intensity[std::min(int(std::abs(d)),1023)]; };
    for (int y = 0; y < std::min(Flight::height,260+drop); ++y) {
        float h = y/(138.f+drop)-1;
        float edge = 34+115*h*h-inset;
        float roll = float(bank)*(.74f+.31f*h);
        for (int x = 0; x < width; ++x) {
            float side = float(std::min(x,width-1-x));
            float u = (360-side)/360;
            float angle = u*u+.24f*h*h;
            float gloss = angle*angle;
            float pane = side-edge;
            float spot = side-(135+72*h*h-79*h)+(x<width/2 ? roll : -roll);
            float light = gloss*13 + 12*reflection(pane*7)
                + (pane < 0 ? 12+27*reflection((pane+31)*6)
                            : 14*reflection(spot*3)+17*reflection((spot+31)*21));
            int tint = int(visibility*light);
            auto& p = pixels[y*width+x];
            auto add = [&](int shift, int ambient) {
                return std::min(255,int((p>>shift)&255)+ambient)<<shift;
            };
            p = add(16,tint/3) | add(8,tint*3/4) | add(0,tint);
        }
    }
}
}

void Flight::drawCockpit(Pixels& output, double visibility, double bank) {
    int drop = int((1-visibility)*211), inset = int((1-visibility)*203);
    glass(output,visibility,bank,inset,drop);
    for (int y = 0; y < height; ++y) {
        int arch = y*166/(166+drop);
        for (int x = 0; x < width; ++x) {
            auto& p = output[y*width+x];
            if (arch < 231) over(p,canopy[arch*width+x+(x < width/2 ? inset : -inset)]);
            if (y >= drop+150) over(p,console[(y-drop)*width+x]);
        }
    }

    frame.fill(0);
    depth.fill(0);
    if (drop+212 < height) {
        for (int side = 0; side < 2; ++side) {
            drawInstrument(side,side ? 601 : 119,264+drop);
            if (drop+253 < height)
                plTextPutStr(camera.get(), side ? 658 : 54, 240+drop, 0, 43, side ? "R" : "L");
        }
    }
    // A banking attitude indicator, seen through the small central lens.
    int z = 319+drop;
    for (int x = -78; x <= 78; ++x) {
        int h = int(std::sqrt(1.-x*x/(82.*82))*23);
        int horizon = int(x*bank*.004);
        for (int y = -h; y < h && z+y < height; ++y) {
            int grid = (y-horizon+60)%9;
            if (grid == 0 || (x+180) % 18 == 0) frame[(z+y)*width+360+x] = 207;
            if (y == horizon) frame[(z+y)*width+360+x] = 214;
        }
    }
    for (int sign : {-1,1}) {
        line(frame, {360+sign*29,z+6}, {360,z-10}, 183);
        line(frame, {360+sign*29,z+6}, {360,z-1}, 181);
        line(frame, {360+sign*8,z+2}, {360,z+7}, 180);
    }
    for (size_t i = 0; i < frame.size(); ++i) {
        if (!frame[i]) continue;
        auto color = palette.data()+3*frame[i];
        output[i] = (color[0]<<16) | (color[1]<<8) | color[2];
    }
}

} // namespace tangerine::credits
