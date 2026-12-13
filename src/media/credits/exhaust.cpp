#include "exhaust.hpp"

#include <algorithm>
#include <limits>

namespace tangerine::credits {
namespace {
constexpr double turn = 6.283185307179586;
constexpr int uvUnit = 65536;
constexpr int rgb[][3] = {
    {10, 25, 43}, {15, 46, 72}, {18, 71, 101}, {29, 105, 134}, {49, 151, 169}, {96, 202, 203},
    {150, 236, 218}, {203, 249, 218}, {250, 234, 168}, {255, 246, 208}, {255, 253, 235}
};

bool stableColor(int i) {
    // The two instrument ramps change during a frame. The dark haze ramp remains
    // useful for faint glows. Keep the bright orange and cream of the ship itself.
    return i < 48 || (i >= 64 && i < 224) || i >= 242;
}

struct Corner { double x, y, q, u, v; };
}

void ExhaustAudio::advance(double bass, double treble, double elapsedSeconds) {
    if (elapsedSeconds <= 0.) return;
    bass = std::clamp(bass, 0., 1.);
    treble = std::clamp(treble, 0., 1.);
    auto follow = [elapsedSeconds](double value, double target, double timeConstant) {
        return target + (value - target) * std::exp(-elapsedSeconds / timeConstant);
    };
    lowEnvelope = follow(lowEnvelope, bass, bass > lowEnvelope ? .018 : .105);
    lowAverage = follow(lowAverage, bass, .48);
    highEnvelope = follow(highEnvelope, treble, treble > highEnvelope ? .025 : .13);
}

double ExhaustAudio::thrust() const {
    // A held bass note keeps the jet extended. A fresh attack adds a short kick.
    return std::min(1., .60 * lowEnvelope + 1.20 * std::max(0., lowEnvelope - lowAverage));
}

void Exhaust::setColors(std::uint8_t* palette) {
    for (int i = 0; i < 11; ++i) {
        int index = i < 6 ? 242 + i : 251 + i - 6;
        std::copy_n(rgb[i], 3, palette + index*3);
    }
}

bool Exhaust::prepare(const std::uint8_t* palette) {
    if (object) return true;
    pl_Obj* node = plObjCreate(nullptr);
    if (!node) return false;
    pl_Mdl* mesh = plMdlCreate(positions.size(), engineOutlets.size() * 2 * segments);
    if (!mesh) { plObjDelete(node); return false; }
    if (!plResAddChild(node, mesh)) {
        plMdlDelete(mesh);
        plObjDelete(node);
        return false;
    }
    node->Model = mesh;
    node->BackfaceCull = false;
    node->GenMatrix = false;
    node->Matrix[0] = node->Matrix[5] = node->Matrix[10] = node->Matrix[15] = 1;
    node->RotMatrix[0] = node->RotMatrix[5] = node->RotMatrix[10] = node->RotMatrix[15] = 1;
    material._PutFace = drawFace;
    buildStrips(mesh);
    bakeTexture();
    buildBlendTable(palette);
    object = node;
    return true;
}

void Exhaust::buildStrips(pl_Mdl* mesh) {
    for (std::size_t e = 0; e < engineOutlets.size(); ++e) {
        const auto& outlet = engineOutlets[e];
        const int base = static_cast<int>(e) * 2 * segments;
        for (int j = 0; j < segments; ++j) {
            double a = turn*j/segments;
            for (int ring = 0; ring < 2; ++ring) {
                const double radius = outlet.radius * (ring ? 1.06 : .61);
                positions[base + 2*j + ring] = {outlet.x + radius*std::cos(a),
                    outlet.y + radius*std::sin(a)};
            }
            int next = (j + 1) % segments;
            const int strip[] = {2*j, 2*next, 2*j+1, 2*next, 2*next+1, 2*j+1};
            for (int k = 0; k < 6; ++k) {
                pl_Face& face = mesh->Faces[base + 2*j + k/3];
                face.Vertices[k%3] = mesh->Vertices + base + strip[k];
                face.MappingV[k%3] = (strip[k] % 2) * (uvUnit-1);
                face.Material = &material;
            }
        }
    }

}

void Exhaust::bakeTexture() {
    for (int x = 0; x < textureSize; ++x) {
        double a = turn*x/textureSize;
        // Integer harmonics meet at the seam and give the trailing lip unequal crests.
        double reach = .80 + .11*std::sin(3*a+.5) + .075*std::sin(5*a-1.3) + .04*std::cos(9*a);
        for (int y = 0; y < textureSize; ++y) {
            double v = (y+.5)/textureSize;
            double ridge = (reach-v-.05)/.14;
            double lip = std::exp(-ridge*ridge*2.2);
            double streak = .5 + .5*std::cos(5*a - 1.8*v + 1.1*std::sin(2*a+v));
            double glow = .16 + .68*std::exp(-v*5) + .36*streak*streak*(1-.5*v) + .70*lip;
            double edge = std::clamp((reach-v)*12., 0., 1.);
            int level = static_cast<int>(std::round(15*std::min(1.,glow)*edge));
            double fromThroat = v - .06*streak;
            int tint = fromThroat < .10 ? 0 : fromThroat < .22 ? 1 : lip > .36 ? rimTint : 2;
            material.texels[y*textureSize+x] = static_cast<std::uint8_t>(tint*levels+level);
        }
    }
}

void Exhaust::buildBlendTable(const std::uint8_t* palette) {
    const int light[][3] = {{242,148,56}, {171,155,109}, {37,119,165}, {78,203,219}};
    const int hotRim[] = {255,165,56};
    for (int tint = 0; tint < rimTint + rimShades; ++tint) {
        int emission[3];
        for (int ch = 0; ch < 3; ++ch) {
            emission[ch] = light[std::min(tint, rimTint)][ch];
            if (tint > rimTint)
                emission[ch] += (hotRim[ch] - emission[ch]) * (tint - rimTint) / (rimShades - 1);
        }
        for (int level = 1; level < levels; ++level) {
            for (int dst = 0; dst < 256; ++dst) {
                int target[3];
                for (int ch = 0; ch < 3; ++ch)
                    target[ch] = std::min(255, palette[3*dst+ch]+emission[ch]*level/(levels-1));
                int closest = dst, best = std::numeric_limits<int>::max();
                for (int i = 0; i < 256; ++i) {
                    if (!stableColor(i) && i != dst) continue;
                    int r = palette[3*i]-target[0], g = palette[3*i+1]-target[1], b = palette[3*i+2]-target[2];
                    int error = 2*r*r + 3*g*g + b*b;
                    if (error < best) { closest = i; best = error; }
                }
                material.blend[tint*levels+level][dst] = static_cast<std::uint8_t>(closest);
            }
        }
    }
}

void Exhaust::updateTexture(double seconds, double intensity, double rimHeat) {
    double turns[] = {.41*seconds+.07, -.35*seconds+.49, .22*std::sin(1.45*seconds+.6)+.73};
    for (int e = 0; e < 3; ++e) {
        int phase = static_cast<int>((turns[e] - std::floor(turns[e]))*uvUnit);
        for (int j = 0; j < segments; ++j) {
            int u = phase + j*uvUnit/segments, next = u + uvUnit/segments;
            auto* f = object->Model->Faces + (e*segments+j)*2;
            f[0].MappingU[0]=u;    f[0].MappingU[1]=next; f[0].MappingU[2]=u;
            f[1].MappingU[0]=next; f[1].MappingU[1]=next; f[1].MappingU[2]=u;
        }
    }
    const int heat = static_cast<int>(std::round(rimHeat * (rimShades - 1)));
    for (int tint = 0; tint <= rimTint; ++tint) {
        const bool rim = tint == rimTint;
        const double gain = std::clamp(intensity * (rim ? .85 + .65 * rimHeat : 1.), 0., 1.5);
        const int shade = rim ? rimTint + heat : tint;
        for (int i = 0; i < levels; ++i) {
            int level = std::min(levels - 1, static_cast<int>(std::round(i * gain)));
            material.gained[tint*levels+i] = static_cast<std::uint8_t>(level ? shade*levels + level : 0);
        }
    }
}

// Plush clips the triangle and supplies screen coordinates and inverse depth.
// Its stock transparent material cannot sample a texture. This material skips
// clear texels and adds light only in front of the existing opaque depth.
void Exhaust::drawFace(pl_Cam* cam, pl_Face* face) {
    const auto& m = *static_cast<const Material*>(face->Material);
    Corner p[3];
    for (int i = 0; i < 3; ++i) {
        double q = face->Scrz[i];
        p[i] = {face->Scrx[i]/1048576., face->Scry[i]/1048576., q,
                face->MappingU[i]*(textureSize/double(uvUnit))*q,
                face->MappingV[i]*(textureSize/double(uvUnit))*q};
    }
    std::sort(p, p+3, [](const Corner& a,const Corner& b){ return a.y < b.y; });
    double y1 = p[1].y-p[0].y, y2 = p[2].y-p[0].y;
    double x1 = p[1].x-p[0].x, x2 = p[2].x-p[0].x, area = x1*y2-x2*y1;
    if (std::abs(area) < 1e-8) return;
    auto gradX = [&](double a, double b){return (a*y2-b*y1)/area;};
    double dq = gradX(p[1].q-p[0].q,p[2].q-p[0].q);
    double du = gradX(p[1].u-p[0].u,p[2].u-p[0].u);
    double dv = gradX(p[1].v-p[0].v,p[2].v-p[0].v);
    int top = std::max(cam->ClipTop,int(std::ceil(p[0].y-.5)));
    int bottom = std::min(cam->ClipBottom,int(std::ceil(p[2].y-.5)));
    for (int y = top; y < bottom; ++y) {
        const Corner& a = y+.5 < p[1].y ? p[0] : p[1];
        const Corner& b = y+.5 < p[1].y ? p[1] : p[2];
        double t = (y+.5-p[0].y)/y2;
        double longX = p[0].x + t*x2;
        double shortX = a.x + (y+.5-a.y)*(b.x-a.x)/(b.y-a.y);
        int left = std::max(cam->ClipLeft,int(std::ceil(std::min(longX,shortX)-.5)));
        int right = std::min(cam->ClipRight,int(std::ceil(std::max(longX,shortX)-.5)));
        double offset = left+.5-longX;
        double q = p[0].q+t*(p[2].q-p[0].q)+offset*dq;
        double u = p[0].u+t*(p[2].u-p[0].u)+offset*du;
        double v = p[0].v+t*(p[2].v-p[0].v)+offset*dv;
        auto index = y*cam->ScreenWidth+left;
        for (int x = left; x < right; ++x,++index,q+=dq,u+=du,v+=dv) {
            if (q <= 0 || (cam->zBuffer && q <= cam->zBuffer[index])) continue;
            double z = 1./q;
            int column = static_cast<int>(u*z) & (textureSize-1);
            int row = std::clamp(static_cast<int>(v*z),0,textureSize-1);
            auto entry = m.gained[m.texels[row*textureSize+column]];
            if (entry) cam->frameBuffer[index] = m.blend[entry][cam->frameBuffer[index]];
        }
    }
}
} // namespace tangerine::credits
