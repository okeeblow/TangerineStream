#include "flight.hpp"
#include "vertex.hpp"

namespace tangerine::credits {
namespace {
constexpr int width = Flight::width, height = Flight::height;

struct Control {
    Vertex point;
    double weight = 1;
};

// A quadratic knot span has just three nonzero basis functions. Clamp the
// ends; double the knots between quadrants for an exact rational ellipse.
struct Basis {
    int first;
    double coefficient[3];
};

std::vector<Basis> basis(int count, int divisions, bool ellipse = false) {
    auto knot = [=](int i) {
        i = std::clamp(i-2, 0, count-2);
        return ellipse ? (i+1)/2 : i;
    };
    std::vector<Basis> samples;
    int span = 2;
    for (int i = 0; i <= divisions; ++i) {
        double t = double(i)*knot(count)/divisions;
        while (span < count-1 && t >= knot(span+1)) ++span;
        double left = knot(span+1)-t, right = t-knot(span);
        double a = left*left/((left+right)*(knot(span+1)-knot(span-1)));
        double c = right*right/((left+right)*(knot(span+2)-knot(span)));
        samples.push_back({span-2, {a, 1-a-c, c}});
    }
    return samples;
}

using Color = std::array<double, 3>;

struct Patch {
    Object surface;
    std::vector<Color> colors;
};

// Evaluate the tensor-product NURBS in homogeneous coordinates. Control
// points are in cockpit units: x right, y down, z towards the pilot.
template<class Net, class Finish>
Patch sculpt(const std::vector<Basis>& across, const std::vector<Basis>& along,
             Net control, Finish finish) {
    int cols = int(across.size()), rows = int(along.size());
    Patch patch{mesh(cols*rows, 2*(cols-1)*(rows-1)), {}};
    auto model = patch.surface->Model;
    std::vector<Vertex> points;
    points.reserve(cols*rows);
    patch.colors.reserve(cols*rows);
    for (auto v : along) {
        for (auto u : across) {
            Vertex p{};
            double total = 0;
            for (int j = 0; j < 3; ++j) {
                for (int i = 0; i < 3; ++i) {
                    auto c = control(u.first+i, v.first+j);
                    double w = u.coefficient[i]*v.coefficient[j]*c.weight;
                    p = p+c.point*w;
                    total += w;
                }
            }
            points.push_back(p*(1/total));
        }
    }
    auto face = model->Faces;
    for (int y = 0; y < rows; ++y) {
        for (int x = 0; x < cols; ++x) {
            int i = y*cols+x;
            auto p = points[i];
            auto du = points[x+1<cols ? i+1 : i]-points[x ? i-1 : i];
            auto dv = points[y+1<rows ? i+cols : i]-points[y ? i-cols : i];
            auto n = unit(cross(du,dv));
            if (n.z < 0) n = n*(-1);
            patch.colors.push_back(finish(p, n, double(x)/(cols-1), double(y)/(rows-1)));

            auto vertex = model->Vertices+i;
            vertex->z = float(width-p.z);
            vertex->x = float((p.x-width/2)*vertex->z/width);
            vertex->y = float((height/2-p.y)*vertex->z/width);
            if (x && y) {
                for (int offset : {-cols, -1}) {
                    face->Vertices[0] = vertex-cols-1;
                    face->Vertices[1] = vertex+offset;
                    face->Vertices[2] = vertex;
                    ++face;
                }
            }
        }
    }
    return patch;
}

// The pilot and the solid trim move together. Render these layers only
// once, at twice the display resolution. Plush interpolates each primary
// in its own 8-bit pass; store coverage with the premultiplied result.
Pixels project(const std::vector<Patch>& patches) {
    std::vector<pl_uChar> plane(4*width*height);
    std::vector<pl_ZBuffer> z(plane.size());
    Camera camera(plCamCreate(width*2, height*2, 1, 90, plane.data(), z.data()), plCamDelete);
    Material shade(plMatCreate());
    if (!camera || !shade) throw std::bad_alloc();
    std::array<pl_uChar, 768> grays;
    for (int i = 0; i < 768; ++i) grays[i] = pl_uChar(i/3);
    shade->ShadeType = PL_SHADE_GOURAUD;
    shade->NumGradients = 256;
    for (int i = 0; i < 3; ++i) {
        shade->Diffuse[i] = 255;
        shade->Specular[i] = 0;
    }
    plMatInit(shade.get());
    plMatMapToPal(shade.get(), grays.data(), 0, 255);

    Pixels pixels(width*height);
    for (int channel = 0; channel < 3; ++channel) {
        std::fill(plane.begin(), plane.end(), 0);
        std::fill(z.begin(), z.end(), 0.f);
        for (auto& patch : patches) {
            auto model = patch.surface->Model;
            for (pl_uInt i = 0; i < model->NumFaces; ++i) {
                auto& face = model->Faces[i];
                face.Material = shade.get();
                for (int k = 0; k < 3; ++k) {
                    auto color = patch.colors[face.Vertices[k]-model->Vertices];
                    face.vsLighting[k] = float(std::clamp(color[channel]/255.,0.,1.));
                }
            }
            render(camera.get(), patch.surface.get());
        }
        for (int y = 0; y < height; ++y) {
            for (int x = 0; x < width; ++x) {
                int a = 4*y*width+2*x, b = a+2*width;
                auto& pixel = pixels[y*width+x];
                if (!channel)
                    pixel = (z[a]>0)+(z[a+1]>0)+(z[b]>0)+(z[b+1]>0);
                pixel = (pixel<<8) | ((plane[a]+plane[a+1]+plane[b]+plane[b+1])/4);
            }
        }
    }
    return pixels;
}

double gleam(double d) { return std::exp(-d*d); }

// Long reflections from the overhead light and the two side windows.
Color alloy(Vertex p, Vertex n, double sheen) {
    Vertex eye = unit({width/2-p.x, height/2-p.y, width-p.z});
    Vertex r = n*(2*dot(n,eye))-eye;
    double sky = gleam((r.y+.59+.18*r.x)*3.2);
    double edge = gleam((std::abs(r.x)-.72)*11)*gleam((r.y+.24)*2);
    double strip = gleam((r.y+.72+.16*r.x)*19);
    double key = gleam((r.x+.37)*4)*gleam((r.y+.55)*5);
    double light = (22+49*n.z+71*sky+70*edge+53*strip+104*key)*sheen;
    return {light*.89, light*1.08+4, light*1.14+10};
}

Patch dashboard() {
    // Rise over both instrument clusters and dip under the windshield.
    static constexpr Vertex shoulders[] = {
        {-67,228,0}, {-8,177,0}, {64,156,15}, {147,162,21}, {215,211,12},
        {256,258,0}, {360,252,9}, {464,258,0}, {505,211,12},
        {573,162,21}, {656,156,15}, {728,177,0}, {787,228,0}
    };
    static constexpr Vertex lip[] = {
        {0,12,-37}, {0,0,-29}, {0,0,-14}, {0,2,-10}, {0,3,-6},
        {0,9,1}, {0,27,6}, {0,67,11}, {0,121,2}, {0,235,-48}
    };
    return sculpt(basis(std::size(shoulders),88), basis(std::size(lip),37),
        [](int i, int j) { return Control{shoulders[i]+lip[j]}; },
        [](Vertex p, Vertex n, double, double v) {
            double light = .38+.48*gleam((v-.52)*3)+.84*gleam((v-.31)*21);
            return alloy(p,n,light);
        });
}

// The metal lip and the glass share a tilted ellipse. The diagonal poles
// have weight cos(pi/4), so each quarter is an exact conic.
Control ellipse(int i, double x, double y, double rx, double ry, double slope, double depth) {
    static constexpr int arc[][2] = {{1,0},{1,1},{0,1},{-1,1},{-1,0},{-1,-1},{0,-1},{1,-1},{1,0}};
    double u = rx*arc[i][0], v = ry*arc[i][1];
    return {{x+u,y+v+slope*u,depth}, i%2 ? .7071067811865476 : 1};
}

Patch bezel(double x, double y, double rx, double ry, double slope) {
    static constexpr Vertex profile[] = {
        {32,23,27}, {21,17,38}, {13,14,60}, {9,10,63}, {6,7,64},
        {4,5,61}, {3,4,50}, {0,0,48}, {-1,-1,49}
    };
    return sculpt(basis(9,88,true), basis(std::size(profile),37),
        [=](int i, int j) {
            auto row = profile[j];
            return ellipse(i,x,y,rx+row.x,ry+row.y,slope,row.z);
        },
        [](Vertex p, Vertex n, double, double v) {
            double glow = gleam((v-.61)*45);
            auto metal = alloy(p,n,.14+.86*gleam((v-.39)*4)+.36*gleam((v-.96)*22));
            return Color{metal[0]+189*glow,metal[1]+91*glow,metal[2]+25*glow};
        });
}

Patch lens(double x, double y, double rx, double ry, double slope) {
    return sculpt(basis(9,88,true), basis(3,21),
        [=](int i, int j) {
            double scale = std::max(.0001,1-j*.5);
            return ellipse(i,x,y,(rx+1)*scale,(ry+1)*scale,slope,j ? 47. : 37.);
        },
        [=](Vertex p, Vertex, double, double v) {
            double u = (p.x-x)/rx, h = (p.y-y)/ry;
            double rim = gleam((v-.07)*10);
            double glint = gleam((h+.61+.31*u+.19*u*u)*14)*gleam((u-.2)*1.9);
            double light = (24*rim+18*gleam((h+.71)*4)+52*glint)*std::min(1.,v*15);
            return Color{3+.49*light, 10+light, 21+light*1.27};
        });
}

Patch pillar(bool right) {
    // The post broadens into a curved shoe behind the raised dash.
    static constexpr Vertex bow[] = {
        {221,-39,26},{135,0,17},{72,59,11},{37,114,8},
        {31,148,10},{48,174,17},{93,198,33},{110,231,47}
    };
    static constexpr Vertex section[] = {
        {-1,0,0},{-.92,0,5},{-.74,0,6},{-.67,0,1},{-.53,0,12},
        {0,0,16},{.53,0,12},{.67,0,1},{.74,0,6},{.92,0,5},{1,0,0}
    };
    return sculpt(basis(std::size(section),32), basis(std::size(bow),53),
        [=](int i, int j) {
            double x = bow[j].x+section[i].x*bow[j].z;
            return Control{{right ? width-x : x,bow[j].y,section[i].z-29}};
        },
        [](Vertex p, Vertex n, double u, double v) {
            double bevel = gleam((u-.10)*22)+gleam((u-.9)*22);
            double shine = .12+.68*bevel+.74*gleam((u-.46)*5);
            return alloy(p,n,shine*(.51+.62*gleam((v-.31)*5)));
        });
}
}

void Flight::buildConsole() {
    std::vector<Patch> surfaces;
    surfaces.push_back(pillar(false));
    surfaces.push_back(pillar(true));
    canopy = project(surfaces);
    surfaces.clear();
    surfaces.push_back(dashboard());
    auto well = [&](double x, double y, double rx, double ry, double slope) {
        surfaces.push_back(bezel(x,y,rx,ry,slope));
        surfaces.push_back(lens(x,y,rx,ry,slope));
    };
    well(119,264,82,60,.22);
    well(601,264,82,60,-.22);
    well(360,319,90,31,0);
    console = project(surfaces);
}

} // namespace tangerine::credits
