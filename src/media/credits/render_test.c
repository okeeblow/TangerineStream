#include <plush/plush.h>

enum { width = 160, height = 120, pixels = width * height };
static uint8_t frame[pixels], reference[pixels], palette[256 * 3];
static float depth[pixels];

static pl_Mat *make_material(int intensity, int transparent)
{
    pl_Mat *material = plMatCreate();
    if (material) {
        material->ShadeType = PL_SHADE_NONE;
        material->Ambient[0] = material->Ambient[1] = material->Ambient[2] = intensity;
        material->Transparent = transparent;
        plMatInit(material);
        plMatMapToPal(material, palette, 0, 255);
    }
    return material;
}

static pl_Obj *make_box(float side, pl_Mat *material)
{
    pl_Obj *box = plObjCreate(NULL);
    if (!box) return NULL;
    box->Model = plMakeBox(side, 2, side, material);
    if (!box->Model) {
        plObjDelete(box);
        return NULL;
    }
    return box;
}

/* Each test object owns one model. Plush can also share models between objects. */
static void delete_test_object(pl_Obj *object)
{
    if (!object) return;
    plMdlDelete(object->Model);
    plObjDelete(object);
}

static void render(pl_Cam *camera, pl_Obj *first, pl_Obj *second)
{
    memset(frame, 0, sizeof(frame));
    memset(depth, 0, sizeof(depth));
    plRenderBegin(camera);
    if (first) plRenderObj(first);
    if (second) plRenderObj(second);
    plRenderEnd();
}

static int check_scene(pl_Cam *camera, pl_Obj *near_box, pl_Obj *far_box, pl_Mat *glass)
{
    const int center = (height / 2) * width + width / 2;
    int index, near_pixels = 0, far_pixels = 0;
    near_box->Zp = 6;
    far_box->Zp = 10;
    render(camera, near_box, far_box);
    for (index = 0; index < pixels; ++index) {
        near_pixels += frame[index] == 200;
        far_pixels += frame[index] == 80;
    }
    if (!near_pixels || !far_pixels || frame[center] != 200 || frame[0] != 0) {
        fputs("Expected two visible boxes, with the near box in front.\n", stderr);
        return 0;
    }
    memcpy(reference, frame, pixels);
    /* Both boxes cross the top and bottom planes of this narrow viewport. */
    camera->ClipTop = height / 2 - 8;
    camera->ClipBottom = height / 2 + 8;
    render(camera, near_box, far_box);
    for (index = 0; index < pixels; ++index) {
        int row = index / width;
        uint8_t expected = row >= camera->ClipTop && row < camera->ClipBottom
            ? reference[index] : 0;
        if (frame[index] != expected) {
            fputs("Clipping changed the visible crop of the boxes.\n", stderr);
            return 0;
        }
    }
    camera->ClipTop = 0;
    camera->ClipBottom = height;
    camera->zBuffer = depth;
    camera->Sort = 0;
    render(camera, far_box, near_box);
    if (memcmp(reference, frame, pixels) || depth[center] <= 0) {
        fputs("Depth-buffered draw disagrees with sorted draw.\n", stderr);
        return 0;
    }
    render(camera, near_box, far_box);
    if (memcmp(reference, frame, pixels)) {
        fputs("Occlusion changed with submission order.\n", stderr);
        return 0;
    }
    near_box->Ya = 35;
    render(camera, near_box, far_box);
    if (!memcmp(reference, frame, pixels) || frame[center] != 200) {
        fputs("Rotating the near box did not produce the expected second frame.\n", stderr);
        return 0;
    }
    camera->zBuffer = NULL;
    camera->Sort = 1;
    plMdlSetMat(near_box->Model, glass);
    render(camera, NULL, near_box);
    uint8_t over_black = frame[center];
    render(camera, far_box, near_box);
    if (abs(over_black - glass->Ambient[0]) > 1 || frame[center] <= over_black) {
        fprintf(stderr, "Translucent foreground over black and gray produced %u and %u.\n",
                (unsigned)over_black, (unsigned)frame[center]);
        return 0;
    }
    return 1;
}

static int check_assets(const char *mesh_path, const char *texture_path, pl_Mat *material)
{
    pl_Obj *mesh = plRead3DSObj(mesh_path, material);
    pl_Texture *texture = plReadPCXTex(texture_path, 0, 1);
    pl_Mdl *model = mesh ? mesh->Model : NULL;
    /* The fixture puts the face chunk before its three vertices. */
    int mesh_ok = model && model->NumFaces == 1 && model->NumVertices == 3 &&
        model->Faces[0].Vertices[0] == &model->Vertices[2] &&
        model->Faces[0].Vertices[1] == &model->Vertices[0] &&
        model->Faces[0].Vertices[2] == &model->Vertices[1] &&
        model->Vertices[0].x == -1 && model->Vertices[1].y == 1;
    /* Palette entries 6 and 5 move to slots 0 and 1 during optimization. */
    static const uint8_t indices[] = {0, 1, 1, 0};
    static const uint8_t colors[] = {90, 60, 30, 30, 60, 90};
    int texture_ok = texture && texture->iWidth == 2 && texture->iHeight == 2 &&
        texture->NumColors == 2 && !memcmp(texture->Data, indices, sizeof(indices)) &&
        !memcmp(texture->PaletteData, colors, sizeof(colors));
    delete_test_object(mesh);
    if (texture) plTexDelete(texture);
    if (!mesh_ok) fputs("3DS mesh indices or coordinates changed.\n", stderr);
    if (!texture_ok) fputs("PCX palette remapping changed the pixels.\n", stderr);
    return mesh_ok && texture_ok;
}

int main(int argc, char **argv)
{
    if (argc != 3) {
        fputs("Usage: plush-render-test triangle.3ds palette.pcx\n", stderr);
        return EXIT_FAILURE;
    }
    int i;
    for (i = 0; i < 256; ++i)
        palette[i * 3] = palette[i * 3 + 1] = palette[i * 3 + 2] = (uint8_t)i;
    pl_Mat *light = make_material(200, 0);
    pl_Mat *dark = make_material(80, 0);
    pl_Mat *glass = make_material(120, 2);
    pl_Obj *near_box = light ? make_box(2, light) : NULL;
    pl_Obj *far_box = dark ? make_box(6, dark) : NULL;
    pl_Cam *camera = plCamCreate(width, height, 1, 90, frame, NULL);
    int passed = camera && near_box && far_box && glass &&
        check_scene(camera, near_box, far_box, glass) && check_assets(argv[1], argv[2], light);
    plCamDelete(camera);
    delete_test_object(far_box);
    delete_test_object(near_box);
    plMatDelete(glass);
    plMatDelete(dark);
    plMatDelete(light);
    if (passed) puts("Plush passed rotation, depth ordering, translucency, 3DS, and PCX checks.");
    return passed ? EXIT_SUCCESS : EXIT_FAILURE;
}
