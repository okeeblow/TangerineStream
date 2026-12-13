#include "flight.hpp"

namespace tangerine::credits {
namespace {
constexpr float fieldOfView = 119;
constexpr double creditInterval = 5;

double smooth(double x) {
    x = std::clamp(x, 0., 1.);
    return x*x*(3-2*x);
}

struct Point { float x, y, z; };
struct Triangle { Point points[3]; int finish; };
enum Finish { pearl, hull, steel, recess, trim, orange, core, glass };
constexpr int paints[][3] = {
    {196,224,213}, {128,171,166}, {79,111,119}, {44,56,73},
    {164,180,169}, {251,143,64}, {255,245,202}, {71,164,191}
};

// The swept wings and triple exhaust of the COOLTRAINER flight demo.
Object spacecraft(const std::array<Material, 8>& materials) {
    std::vector<Triangle> faces;
    auto triangle = [&](Point a, Point b, Point c, int color) {
        faces.push_back({{a,b,c}, color});
    };
    auto quad = [&](Point a, Point b, Point c, Point d, int color) {
        triangle(a,b,c,color);
        triangle(a,c,d,color);
    };
    // Join two elliptical sections. A zero-radius end closes the section.
    auto tube = [&](Point a, float rx, float ry, Point b, float sx, float sy, int finish) {
        Point lastA{}, lastB{};
        for (int i = 0; i <= 10; ++i) {
            float angle = i*.62831853f, x = std::cos(angle), y = std::sin(angle);
            Point nextA{a.x+rx*x,a.y+ry*y,a.z}, nextB{b.x+sx*x,b.y+sy*y,b.z};
            if (i) {
                triangle(lastA,nextA,nextB,finish);
                if (sx) triangle(lastA,nextB,lastB,finish);
            }
            lastA = nextA;
            lastB = nextB;
        }
    };
    tube({0,0,-1.8f},.84f,.56f, {0,0,-.4f},1.15f,.64f,hull);
    tube({0,0,-.4f},1.15f,.64f, {0,.04f,3},0,0,pearl);
    tube({0,.48f,-.35f},.64f,.28f, {0,.49f,.74f},.55f,.36f,glass);
    tube({0,.49f,.74f},.55f,.36f, {0,.26f,1.72f},0,0,glass);
    triangle({0,.45f,-.15f},{0,1.3f,-1.63f},{0,.52f,-1.5f},hull);
    for (float side : {-1.f,1.f}) {
        Point tip{side*3.77f,.82f,-2.33f};
        Point front[] = {{side*.53f,.05f,1.8f}, {side*1.18f,.15f,.64f},
                         {side*2.05f,.26f,-.48f}, {side*2.92f,.45f,-1.43f}};
        Point rear[] = {{side*.61f,-.16f,-1.5f}, {side*1.34f,-.08f,-1.42f},
                        {side*2.18f,.12f,-1.47f}, {side*2.98f,.39f,-1.77f}};
        Point ridge[4];
        for (int i = 0; i < 4; ++i) {
            ridge[i] = {(front[i].x+rear[i].x)/2, (front[i].y+rear[i].y)/2+.045f*(4-i),
                        (front[i].z+rear[i].z)/2};
            if (!i) continue;
            quad(front[i-1],front[i],ridge[i],ridge[i-1],i == 3 ? trim : pearl);
            quad(ridge[i-1],ridge[i],rear[i],rear[i-1],i == 2 ? steel : hull);
        }
        triangle(front[3],tip,ridge[3],orange);
        triangle(rear[3],ridge[3],tip,hull);
    }
    for (const auto& engine : engineOutlets) {
        float x = float(engine.x), y = float(engine.y), z = float(engine.z), r = float(engine.radius);
        tube({x,y,z},r,r, {x,y,z+.42f},1.12f*r,1.12f*r,steel);
        tube({x,y,z+.42f},1.12f*r,1.12f*r, {x,y,z+2},0,0,hull);
        tube({x,y,z},r,r, {x,y,z-.03f},.76f*r,.76f*r,trim);
        tube({x,y,z-.03f},.76f*r,.76f*r, {x,y,z},0,0,recess);
        for (int i = 0; i < 3; ++i) {
            float a = 1.5707963f + i*2.0943951f;
            float u = x+.34f*r*std::cos(a), v = y+.34f*r*std::sin(a);
            tube({u,v,z-.06f},.28f*r,.28f*r, {u,v,z-.09f},.19f*r,.19f*r,orange);
            tube({u,v,z-.09f},.19f*r,.19f*r, {u,v,z-.095f},0,0,core);
        }
    }

    auto ship = mesh(int(faces.size())*3, int(faces.size()));
    ship->GenMatrix = false;
    ship->BackfaceIllumination = true;
    for (size_t i = 0; i < faces.size(); ++i) {
        auto& face = ship->Model->Faces[i];
        face.Material = materials[faces[i].finish].get();
        for (int j = 0; j < 3; ++j) {
            auto p = faces[i].points[j];
            auto v = face.Vertices[j] = ship->Model->Vertices + i*3+j;
            v->x = p.x; v->y = p.y; v->z = p.z;
        }
    }
    plMdlCalcNormals(ship->Model);
    return ship;
}
}

Flight::Flight() : camera(plCamCreate(width, height, 1, fieldOfView, frame.data(), depth.data()), plCamDelete) {
    if (!camera) throw std::bad_alloc();
    sky.prepare();
    Haze::Palette clouds;
    sky.draw(frame, clouds, 0, 0, 0);
    for (int i = 0; i < 31; ++i) {
        palette[3*i+3] = clouds[i].red;
        palette[3*i+4] = clouds[i].green;
        palette[3*i+5] = clouds[i].blue;
    }
    for (int i = 0; i < 16; ++i) {
        palette[3*i+96] = 56+12*i;
        palette[3*i+97] = 69+11*i;
        palette[3*i+98] = 94+10*i;
    }
    for (int i = 0; i < 8; ++i) {
        hull[i].reset(plMatCreate());
        if (!hull[i]) throw std::bad_alloc();
        auto& m = *hull[i];
        m.ShadeType = PL_SHADE_FLAT;
        for (int ch = 0; ch < 3; ++ch) {
            int color = paints[i][ch];
            m.Ambient[ch] = i == core || i == orange ? color : color/4;
            m.Diffuse[ch] = color - m.Ambient[ch];
            m.Specular[ch] = 0;
            for (int j = 0; j < 20; ++j)
                palette[(64+i*20+j)*3+ch] = static_cast<std::uint8_t>(color*(j+5)/24);
        }
        plMatInit(&m);
        plMatMapToPal(&m, palette.data(), 64+i*20, 83+i*20);
    }
    ship = spacecraft(hull);
    prepareInstruments();
    Exhaust::setColors(palette.data());
    if (!exhaust.prepare(palette.data())) throw std::bad_alloc();
    // Finish the fixed geometry before flight, not halfway into a camera move.
    buildConsole();
}

void Flight::advance(double dt, Music music, bool cockpit) {
    // Turn around smoothly even if the listener pauses halfway through launch.
    exterior = std::clamp(exterior + (cockpit ? -dt : dt)/2.4, 0., 1.);
    launch = std::clamp(launch + (music.playing ? dt/1.65 : -dt/1.1), 0., 1.);
    if (!music.playing) music = {};
    auto follow = [dt](double value, double target, double attack, double release) {
        return target + (value-target)*std::exp(-dt/(target>value ? attack : release));
    };
    bass = follow(bass, music.bass, .085, .32);
    treble = follow(treble, music.treble, .027, .14);
    // The host VU gives peaks rather than the demo DSP's short-window RMS.
    meters[0] = follow(meters[0], smooth((music.left-.10)/.33), .009, .053);
    meters[1] = follow(meters[1], smooth((music.right-.10)/.33), .009, .053);
    engines.advance(music.bass, music.treble, dt);
    if (!launch && !music.playing) {
        bass = treble = meters[0] = meters[1] = 0;
        engines = {};
    }
    double fly = smooth(launch);
    clock += dt*fly*(.77+.66*bass);
    instrumentClock += dt*(.77+.66*bass*fly);
    creditSeconds += dt;
    drift += dt*fly*bass*1.8;
}

void Flight::drawStars(float* view, double dt, float fly) {
    // At idle move along the camera's right vector, so the stars drift left
    // in either view. Keep the displacement on takeoff, not the sideways speed.
    constexpr float span[] = {310,236,144};
    double speed = fly*(11+22*engines.thrust());
    for (int i = 0; i < 3; ++i) {
        double step = dt*(.24*(1-fly)*view[i] + (i == 2 ? speed : 0));
        travel[i] = std::fmod(travel[i]+step+span[i],span[i]);
    }

    // Project stars in the same rotating camera as the hull. The trail spans a
    // short, fixed exposure in world space, independent of the display rate.
    const float focal = width/std::tan(fieldOfView*float(PL_PI)/360);
    std::uint32_t seed = 19097;
    auto coordinate = [&](int i) {
        seed = 1664525*seed + 1013904223;
        float value = (seed >> 8)/16777216.f*span[i]-float(travel[i]);
        return value < 0 ? value+span[i] : value;
    };
    for (int i = 0; i < 2777; ++i) {
        float x = coordinate(0)-span[0]/2, y = coordinate(1)-span[1]/2;
        float z = coordinate(2);
        Point p;
        plMatrixApply(view, x, y, z-6, &p.x, &p.y, &p.z);
        if (p.z < 2) continue;
        float u = p.x*focal/p.z, v = p.y*focal/p.z;
        int cx = width/2 + int(u), cy = height/2 - int(v);
        if (cx < 1 || cy < 1 || cx >= width-1 || cy >= height-1) continue;
        float streak = float(speed*.037/(p.z+speed*.037*view[10]));
        float dx = streak*(focal*view[2]-u*view[10]);
        float dy = streak*(v*view[10]-focal*view[6]);
        int length = std::min(22, int(std::max(std::abs(dx), std::abs(dy))));
        double glint = std::max(0., std::sin(i*1.7+clock*3.7));
        int tint = std::clamp(46-int(p.z/9)+int(12*treble*glint*glint), 32, 47);
        for (int j = 1; j <= length; ++j) {
            int px = cx + int(dx*j/length), py = cy + int(dy*j/length);
            if (px < 0 || px >= width || py < 0 || py >= height) break;
            frame[py*width+px] = 32+(tint-32)*(length-j)/length;
        }
        int index = cy*width+cx;
        if (fly < 1 && !length) {
            // Split a slow point between pixels instead of stepping a whole
            // pixel once a second. Ease back to the original sharp flight trails.
            float offset = (u-int(u))*(1-fly);
            int first = index-(offset < 0);
            float fraction = offset < 0 ? 1+offset : offset;
            // Levels 1–4 are the fractional shades, 5–20 the normal star ramp.
            auto light = [&](int at, float amount) {
                int level = int(amount+.5f);
                if (level) frame[at] = level < 5 ? 48+(level-1) : 32+(level-5);
            };
            int center = (tint-32)+5, halo = tint >= 45 ? center-7 : 0;
            if (cx > 1) light(first-1, halo*(1-fraction));
            light(first, center*(1-fraction)+halo*fraction);
            light(first+1, center*fraction);
            light(first+width, halo*(1-fraction));
            light(first+width+1, halo*fraction);
            continue;
        }
        frame[index] = tint;
        if (tint >= 45) frame[index-1] = frame[index+width] = tint-7;
        if (tint == 47) frame[index+1] = frame[index-width] = 40;
    }
}

void Flight::draw(Pixels& output, double elapsedSeconds, Music music, bool showCredits, bool cockpit) {
    elapsedSeconds = std::clamp(elapsedSeconds, 0., .1);
    advance(elapsedSeconds, music, cockpit);
    const float fly = float(smooth(launch)), pull = float(smooth(exterior));
    const float t = float(clock), power = float(engines.thrust());
    Haze::Palette clouds;
    sky.draw(frame, clouds, bass*fly, treble*fly, drift);

    // The camera lags behind the turn. Bank into it first, then let the nose
    // and the camera sweep across the starfield at different rates.
    float bank = fly*(33+16*float(bass))*std::sin(.89f*t+.47f);
    float orbit = -17 + fly*(21 + 32*std::sin(.63f*t-.5f));
    float elevation = 24 + fly*(9*std::cos(.82f*t) - 6);
    float range = 9.3f + fly*(4 + 1.8f*std::cos(.72f*t) + .8f*power);
    // Level with the wings and pass above the tail on the way to the canopy.
    float chase = float(smooth((pull-.24f)/.76f));
    float x = fly*chase*1.93f*std::sin(.89f*t-.36f);
    float y = chase*(.16f + fly*(.69f*std::sin(1.16f*t) + .32f*power))
              - (1-chase)*(1.22f + 1.13f*std::sin(3.14f*pull));
    float z = pull*range + .48f*(1-pull);
    float view[16], matrix[16];
    plMatrixRotate(view, 2, orbit*chase);
    plMatrixRotate(matrix, 1, elevation*chase);
    plMatrixMultiply(view, matrix);
    plMatrixRotate(matrix, 3, -bank*(1-.78f*chase));
    plMatrixMultiply(view, matrix);
    plMatrixRotate(ship->RotMatrix, 3, bank);
    plMatrixMultiply(ship->RotMatrix, view);
    std::copy_n(ship->RotMatrix, 16, ship->Matrix);
    plMatrixTranslate(matrix, x, y, z);
    plMatrixMultiply(ship->Matrix, matrix);
    plMatrixMultiply(view, matrix);
    drawStars(view, elapsedSeconds, fly);

    depth.fill(0);
    pl_Light sun{};
    plRenderBegin(camera.get());
    plRenderLight(plLightSet(&sun, PL_LIGHT_VECTOR, -55, -34, 0, 1, 0));
    plRenderObj(ship.get());
    plRenderEnd();
    exhaust.draw(camera.get(), clock, smooth(launch*5)*smooth((z-3)/2)*(.84+.16*bass), engines,
        [&](float x, float y, float z) {
            Point p;
            plMatrixApply(ship->Matrix, x, y, z, &p.x, &p.y, &p.z);
            return p;
        });

    if (showCredits) {
        int center = exterior < .69 ? width/2 : 98;
        int top = exterior < .69 ? 15 : height-53;
        double phase = std::fmod(creditSeconds, 2*creditInterval);
        double into = std::fmod(phase, creditInterval);
        double fade = smooth((creditInterval-into)/.222);
        if (creditSeconds >= creditInterval) fade *= smooth(into/.222);
        auto credit = [&](const auto& text, int y, int ink) {
            int left = center - 4*(int(sizeof(text))-1); // Plush's 8-pixel font
            plTextPutStr(camera.get(), left+1, y+1, 0, 0, text);
            plTextPutStr(camera.get(), left, y, 0, 32+int((ink-32)*fade+.5), text);
        };
        if (phase < creditInterval) {
            credit("Brought to you by", top, 42);
            credit("COOLTRAINER Allison", top+18, 47);
        } else {
            credit("cooltrainer.org", top+9, 47);
        }
    }
    std::uint32_t colors[256];
    for (int i = 0; i < 256; ++i) {
        const auto p = palette.data()+3*i;
        colors[i] = (p[0]<<16) | (p[1]<<8) | p[2];
    }
    for (size_t i = 0; i < clouds.size(); ++i) {
        auto c = clouds[i];
        colors[Haze::firstColor+i] = (c.red<<16) | (c.green<<8) | c.blue;
    }
    // The instruments use their own pass, leaving room below the dimmest
    // star for four fractional intensities in the sky pass.
    for (int i = 1; i <= 4; ++i) {
        auto dim = palette.data()+32*3;
        colors[47+i] = ((dim[0]*i/5)<<16) | ((dim[1]*i/5)<<8) | (dim[2]*i/5);
    }
    // Coals at rest, white-hot at ignition.
    int heat = int(255*smooth(launch*5));
    colors[64+core*20+19] = ((135+120*heat/255)<<16) | ((42+203*heat/255)<<8) | (12+190*heat/255);
    output.resize(frame.size());
    std::transform(frame.begin(), frame.end(), output.begin(), [&](auto index) { return colors[index]; });
    if (exterior < .49) drawCockpit(output, 1-smooth(exterior/.49), bank);
}

} // namespace tangerine::credits
