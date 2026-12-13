#include "flight.hpp"

namespace tangerine::credits {
namespace {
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
        Point root{side*.53f,.05f,1.8f}, tip{side*3.77f,.82f,-2.33f};
        Point leading{side*2.05f,.26f,-.48f}, trailing{side*2.18f,.12f,-1.47f};
        Point ridge{side*2.09f,.46f,-.92f}, tail{side*.61f,-.16f,-1.5f};
        Point stripe{side*2.12f,.43f,-1.06f};
        triangle(root,leading,ridge,pearl);
        triangle(root,ridge,tail,hull);
        triangle(leading,tip,ridge,trim);
        triangle(ridge,tip,stripe,orange);
        quad(tail,ridge,stripe,trailing,steel);
        triangle(stripe,tip,trailing,hull);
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

Flight::Flight() : camera(plCamCreate(width, height, 1, 131, frame.data(), depth.data()), plCamDelete) {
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
    Exhaust::setColors(palette.data());
    if (!exhaust.prepare(palette.data())) throw std::bad_alloc();
}

void Flight::draw(Pixels& output, double seconds, bool showCredits) {
    Haze::Palette clouds;
    sky.draw(frame, clouds, .22, .19, seconds*.3);
    std::uint32_t seed = 19097;
    auto random = [&] {
        seed = 1664525*seed + 1013904223;
        return (seed >> 8)/16777216.;
    };
    for (int i = 0; i < 1500; ++i) {
        double x = (random()-.5)*width, y = (random()-.5)*height;
        double z = 1 - std::fmod(random()+seconds*.058, 1.);
        int u = width/2 + int(x/(z+.03)), v = height/2 + int(y/(z+.03));
        if (u < 1 || v < 1 || u >= width-1 || v >= height-1) continue;
        int index = v*width+u;
        frame[index] = 47-int(z*15);
        if (z < .28) frame[index-1] = frame[index+width] = 37;
    }

    // Use the same transform for the hull and the separate translucent pass.
    float t = float(seconds), matrix[16];
    plMatrixRotate(ship->RotMatrix, 1, 27 + 12*std::sin(t*.49f));
    plMatrixRotate(matrix, 2, 38*std::sin(t*.34f));
    plMatrixMultiply(ship->RotMatrix, matrix);
    plMatrixRotate(matrix, 3, 34*std::sin(t*.56f+.7f));
    plMatrixMultiply(ship->RotMatrix, matrix);
    std::copy_n(ship->RotMatrix, 16, ship->Matrix);
    plMatrixTranslate(matrix, .53f*std::sin(t*.42f), .42f, 11.2f+2*std::cos(t*.45f));
    plMatrixMultiply(ship->Matrix, matrix);
    depth.fill(0);
    pl_Light sun{};
    plRenderBegin(camera.get());
    plRenderLight(plLightSet(&sun, PL_LIGHT_VECTOR, -55, -34, 0, 1, 0));
    plRenderObj(ship.get());
    plRenderEnd();
    exhaust.draw(camera.get(), seconds, .96, engines, [&](float x, float y, float z) {
        Point p{};
        plMatrixApply(ship->Matrix, x, y, z, &p.x, &p.y, &p.z);
        return p;
    });

    if (showCredits) {
        constexpr auto credit = "COOLTRAINER Allison";
        plTextPutStr(camera.get(), 23, height-34, 0, 0, credit);
        plTextPutStr(camera.get(), 22, height-35, 0, 47, credit);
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
    output.resize(frame.size());
    std::transform(frame.begin(), frame.end(), output.begin(), [&](auto index) { return colors[index]; });
}

} // namespace tangerine::credits
