#pragma once

#include <plush/plush.h>
#include <cstdint>
#include <memory>
#include <vector>

namespace tangerine::credits {

using Pixels = std::vector<std::uint32_t>; // Top-down BGRX DIB
using Camera = std::unique_ptr<pl_Cam, decltype(&plCamDelete)>;
using Object = std::unique_ptr<pl_Obj, decltype(&plObjDelete)>;
struct FreeMaterial { void operator()(pl_Mat* p) const { plMatDelete(p); } };
using Material = std::unique_ptr<pl_Mat, FreeMaterial>;

inline Object mesh(int vertices, int triangles) {
    Object object(plObjCreate(nullptr), plObjDelete);
    if (!object) throw std::bad_alloc();
    object->BackfaceCull = false;
    object->Model = plMdlCreate(vertices, triangles);
    if (!object->Model || !plResAddChild(object.get(), object->Model)) {
        plMdlDelete(object->Model);
        throw std::bad_alloc();
    }
    return object;
}

inline void render(pl_Cam* camera, pl_Obj* object) {
    plRenderBegin(camera);
    plRenderObj(object);
    plRenderEnd();
}

} // namespace tangerine::credits
