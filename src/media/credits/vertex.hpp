#pragma once

#include <cmath>

namespace tangerine::credits {

struct Vertex {
    double x, y, z;
    Vertex operator+(Vertex b) const { return {x+b.x, y+b.y, z+b.z}; }
    Vertex operator-(Vertex b) const { return {x-b.x, y-b.y, z-b.z}; }
    Vertex operator*(double k) const { return {x*k, y*k, z*k}; }
};

inline double dot(Vertex a, Vertex b) { return a.x*b.x+a.y*b.y+a.z*b.z; }
inline Vertex unit(Vertex a) { return a*(1/std::sqrt(dot(a,a))); }
inline Vertex cross(Vertex a, Vertex b) {
    return {a.y*b.z-a.z*b.y, a.z*b.x-a.x*b.z, a.x*b.y-a.y*b.x};
}

} // namespace tangerine::credits
