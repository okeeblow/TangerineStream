#include "title.hpp"

#include <algorithm>
#include <cmath>
#include <stdexcept>

namespace tangerine::credits {
namespace {
using Byte = std::uint8_t;

unsigned rgb(int r, int g, int b) {
    return (std::clamp(r, 0, 255) << 16) | (std::clamp(g, 0, 255) << 8) | std::clamp(b, 0, 255);
}

unsigned tint(unsigned color, int alpha) {
    return (((color & 0xff00ff) * alpha >> 8) & 0xff00ff) |
           (((color & 0x00ff00) * alpha >> 8) & 0x00ff00);
}

// A tile of smoothly varying density for the light shafts. Sample it along
// the projection, so the bright patches travel out of the cutout.
std::vector<Byte> density() {
    std::vector<Byte> tile(256*256);
    std::uint32_t seed = 3701;
    auto sample = [&](int x, int y) { return tile[((y&255)<<8) + (x&255)]; };
    for (int scale : {16, 8, 4, 2}) {
        for (int y = 0; y < 256; y += scale) {
            for (int x = 0; x < 256; x += scale) {
                seed = 1664525*seed + 1013904223;
                tile[256*y+x] += seed >> 26;
            }
        }
        for (int y = 0; y < 256; ++y) {
            for (int x = 0; x < 256; ++x) {
                int u = x%scale, v = y%scale;
                auto line = [&](int row) {
                    return sample(x-u,row)*(scale-u) + sample(x-u+scale,row)*u;
                };
                tile[256*y+x] = (line(y-v)*(scale-v) + line(y-v+scale)*v)/(scale*scale);
            }
        }
    }
    return tile;
}
}

Title::Title(Pixels artwork)
    : art(std::move(artwork)), rim(width*rows), beam(rim.size()), light(rim.size()), noise(density()),
      depth(rim.size()), camera(plCamCreate(width, rows, 1, 90, beam.data(), depth.data()), plCamDelete) {
    if (art.size() != width*height) throw std::invalid_argument("Invalid title artwork");
    if (!camera || !emission) throw std::bad_alloc();
    trace();

    // Gouraud intensity measures the remaining distance to the eye end of
    // each shaft. Apply the lamp color only after the projections overlap.
    Byte gray[768];
    for (int i = 0; i < 256; ++i) {
        gray[3*i] = gray[3*i+1] = gray[3*i+2] = static_cast<Byte>(i);
        const int hot = std::max(0, i-89), core = std::max(0, i-202);
        palette[0][i] = rgb(2*i, i/4 + hot*5/4, i/20 + core*3);
        palette[1][i] = rgb(i/8 + hot/2 + core*3, i + i/6, 2*i);
        palette[2][i] = rgb(i + hot/2, i/3 + hot/2 + core*2, 2*i);
    }
    emission->ShadeType = PL_SHADE_GOURAUD;
    emission->NumGradients = 256;
    plMatInit(emission.get());
    plMatMapToPal(emission.get(), gray, 0, 255);
    emission->_PutFace = [](pl_Cam* cam, pl_Face* face) {
        // Where two shafts cross, take the stronger light, not the nearer
        // surface. Let Plush interpolate intensity into its depth buffer.
        std::copy_n(face->Shades, 3, face->Scrz);
        plPF_SolidG(cam, face);
    };
    camera->Sort = 0;
    halo = mesh(static_cast<int>(edges.size())*2, static_cast<int>(edges.size()));
    for (size_t i = 0; i < edges.size(); i += 2) {
        constexpr int strip[] = {0, 2, 1, 1, 2, 3};
        for (int k = 0; k < 6; ++k) {
            auto& face = halo->Model->Faces[i+k/3];
            face.Material = emission.get();
            face.Vertices[k%3] = halo->Model->Vertices + 2*i + strip[k];
            face.vsLighting[k%3] = strip[k]%2 ? 0.f : 1.f;
        }
    }
}

void Title::trace() {
    // Trace the 50% contour, including the holes in the O's, R's and A. Each
    // crossing is shared by the cells on either side, even during a flare.
    auto ink = [&](int x, int y) { return int(art[y*width+x] & 255); };
    constexpr int step = 3;
    for (int y = 6; y < rows-6; y += step) {
        for (int x = 6; x < width-6; x += step) {
            const int dx[] = {0, step, step, 0, 0}, dy[] = {0, 0, step, step, 0};
            for (int i = 0; i < 4; ++i) {
                int a = ink(x+dx[i], y+dy[i]), b = ink(x+dx[i+1], y+dy[i+1]);
                if ((a < 128) == (b < 128)) continue;
                float t = (127.5f-a)/(b-a);
                float u = x + dx[i] + t*(dx[i+1]-dx[i]);
                float v = y + dy[i] + t*(dy[i+1]-dy[i]);
                int px = int(u+.5f), py = int(v+.5f);
                float nx = 0, ny = 0;
                for (int j = -2; j <= 2; ++j) {
                    nx += ink(px-2, py+j) - ink(px+2, py+j);
                    ny += ink(px+j, py-2) - ink(px+j, py+2);
                }
                float length = std::max(1.f, std::sqrt(nx*nx + ny*ny));
                edges.push_back({u-width/2, rows/2-v, nx/length, -ny/length});
            }
        }
    }
    if (edges.empty() || edges.size() >= PL_MAX_TRIANGLES) throw std::invalid_argument("Invalid title contours");

    // Keep the letter faces black. The short, steep ramp lights the lip of
    // each cutout; the second lights the surrounding surface.
    std::vector<float> distance(rim.size(), 80);
    for (size_t i = 0; i < rim.size(); ++i)
        if (art[i] & 255) distance[i] = 1 - (art[i] & 255)/255.f;
    for (int direction : {1, -1}) {
        for (int j = width+1; j < int(rim.size())-width-1; ++j) {
            auto p = distance.data() + (direction == 1 ? j : int(rim.size())-1-j);
            auto row = p - direction*width;
            *p = std::min({*p, p[-direction]+1, *row+1, row[-1]+1.414f, row[1]+1.414f});
        }
    }
    for (size_t i = 0; i < rim.size(); ++i) {
        float d = distance[i];
        int x = i%width, y = i/width;
        int border = std::min({x, width-1-x, y, rows-1-y});
        int wall = border > 4 ? (255 - ink(x-1,y-3))/9 + (255 - ink(x+1,y+2))/22 : 0;
        rim[i] = {static_cast<Byte>(99*std::exp(-d*.73f) + 73*std::exp(-d*.109f)),
                  static_cast<Byte>(art[i] & 255), static_cast<Byte>(wall),
                  static_cast<Byte>(std::min(255, border*6))};
    }
}

void Title::project(float x, float y, float spread, float time, float gain) {
    // The rear edge is fixed to the stencil. Open the opposite end towards
    // the camera, putting the vanishing point behind the moving lamp.
    std::fill(beam.begin(), beam.end(), 0);
    std::fill(depth.begin(), depth.end(), 0.f);
    auto vertices = halo->Model->Vertices;
    for (size_t i = 0; i < edges.size(); ++i) {
        const auto& e = edges[i];
        auto v = vertices + i*2;
        v[0].x = e.x; v[0].y = e.y; v[0].z = width;
        float dx = e.x*spread+x, dy = (1.12f+spread)*e.y+y;
        if (dx*e.nx+dy*e.ny < -2) {
            v[1] = v[0];
        } else {
            v[1].z = width*(1-spread);
            v[1].x = e.x+x + 2*e.nx;
            v[1].y = 2.12f*e.y+y + 2*e.ny;
        }
    }
    render(camera.get(), halo.get());

    // Follow each ray back to the stencil, then move the density map
    // along its length. Interpolate between rows even above 60 Hz.
    const int scroll = int(256*std::fmod(46*time, 256.f));
    const int dx = int(x*256), dy = int(y*256), slope = int(spread*256);
    const int power = int(gain*256);
    for (int row = 0; row < rows; ++row) {
        for (int col = 0; col < width; ++col) {
            int i = row*width+col;
            if (!beam[i] || rim[i].coverage == 255) continue;
            int d = 255-beam[i];
            int u = col - ((d*((col-width/2)*slope+dx))>>16);
            int v = row - ((d*((row-rows/2)*141-dy/2))>>16);
            int offset = v*256 + scroll - d*51;
            int index = (offset&0xff00) + (u&255);
            int texture = noise[index] +
                ((noise[(index+256)&65535] - noise[index])*(offset&255) >> 8);
            int intensity = power*beam[i]*(texture+84)>>16;
            light[i] = static_cast<Byte>(std::min(255, intensity+light[i]));
        }
    }
}

void Title::draw(Pixels& frame, Effect effect, double seconds, float bass, float treble, int displayWidth) {
    const float t = static_cast<float>(seconds);
    drawTitle(frame, effect, t, t*1.257f+1.f, t*1.53f, float(std::fmod(23*seconds, 256.)), bass, treble, displayWidth);
}

void Title::drawLoop(Pixels& frame, double phase, int displayWidth) {
    // Two light-map wraps at 46 texels/s, two pulses, three orbits and one peel repeat.
    constexpr double turn = 6.283185307179586;
    drawTitle(frame, Effect::twin, float(phase*512/46), float(phase*2*turn+1), float(phase*3*turn),
           float(phase*256), 0, 0, displayWidth);
}

void Title::drawTitle(Pixels& frame, Effect effect, float t, float pulseAngle, float twinAngle, float drift,
                   float bass, float treble, int displayWidth) {
    const float pulse = .66f + .39f*std::sin(pulseAngle);
    std::fill(light.begin(), light.end(), 0);
    // Bass opens the shafts toward the viewer. Highs stir the light inside
    // them without changing the idle lamp paths or the faces of the letters.
    auto lamp = [&](float x, float y, float spread, float time, float gain) {
        project(x, y+16*bass, spread+.048f*bass, time+.087f*treble,
                gain*(1+.32f*bass+.27f*treble));
    };
    if (effect == Effect::flare) {
        lamp(21*std::sin(t*.57f), 36+9*pulse, .093f+.089f*pulse, t, pulse);
    } else if (effect == Effect::sweep) {
        lamp(77*std::sin(t*1.26f), 26+26*std::cos(t*1.26f), .095f, t, .94f);
    } else {
        float dx = 55*std::cos(twinAngle), dy = 32*std::sin(twinAngle);
        lamp(dx, 27+dy, .12f, t, .67f);
        lamp(-dx, 27-dy, .12f, t+4, .67f);
    }

    const auto& colors = palette[static_cast<int>(effect)];
    frame.resize(art.size());
    for (size_t i = 0; i < light.size(); ++i) {
        const auto& edge = rim[i];
        int level = std::min(255, edge.light + (light[i]*edge.fade >> 8));
        frame[i] = tint(colors[level], 256-edge.coverage) + tint(colors[edge.wall], edge.coverage);
    }
    // Halftone reduction softens the peel. Boost its contrast down to 40% size,
    // then cap it so the darker flecks don't break up the small letters.
    const float peelContrast = width / (3.f * std::clamp(displayWidth, width*2/5, width));
    const float fraction = drift - int(drift);
    for (int row = rows; row < height; ++row) {
        const auto* peel = noise.data() + (row&255)*256;
        for (int col = 0; col < width; ++col) {
            int i = row*width+col;
            if (!(art[i]&255)) { frame[i] = 0; continue; }
            int x = (col+int(drift))&255;
            float texture = peel[x] + fraction*(peel[(x+1)&255]-peel[x]);
            int g = int(149 + 30*pulse) + int((texture-128)*peelContrast) + (324-row)*2;
            frame[i] = tint(rgb(255, g, g/5), art[i] & 255);
        }
    }
}

} // namespace tangerine::credits
