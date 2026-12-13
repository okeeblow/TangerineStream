#include <plush/plush.h>

static int count_objects(pl_Obj *object, void *count)
{
    (void)object;
    ++*(int *)count;
    return 0;
}

static int check_hierarchy(pl_Obj *root, pl_Mat *material)
{
    pl_Obj *box, *group, *node;
    pl_Cam *camera;
    pl_uChar pixels[64 * 48] = {0};
    int i, count = 0;

    /* The first child is visited last. It must still render after 20 siblings. */
    box = plObjCreate(root);
    if (!box) return 0;
    box->Model = plMakeBox(2, 2, 2, material);
    if (!box->Model || !plResAddChild(box, box->Model)) return 0;
    plObjSetName(box, "mesh");
    plObjSetName(box, "box");
    for (i = 0; i < 20; ++i)
        if (!plObjCreate(root)) return 0;
    group = plObjCreate(root);
    if (!group || plObjFind(root, "box") != box || plObjFind(root, "mesh")) return 0;
    plObjEnumerate(root, count_objects, &count);
    if (count != 23) return 0;
    if (plObjAddChild(box, root) || root->Parent) return 0;

    root->Zp = 8;
    camera = plCamCreate(64, 48, 1, 90, pixels, NULL);
    if (!camera) return 0;
    plRenderBegin(camera);
    plRenderObj(root);
    plRenderEnd();
    plCamDelete(camera);
    if (pixels[24 * 64 + 32] != 200 || pixels[0]) return 0;

    if (plObjAddChild(group, box) != box || group->Children != box) return 0;
    node = plObjRemoveParent(box);
    if (node != box || group->Children || box->Parent) return 0;
    plObjDelete(box);
    return plObjFind(root, "box") == NULL;
}

int main(void)
{
    pl_uChar palette[256 * 3];
    pl_Mat *material = plMatCreate();
    pl_Obj *root = plObjCreate(NULL);
    int i, passed = 0;
    if (material && root) {
        for (i = 0; i < 256; ++i)
            palette[i * 3] = palette[i * 3 + 1] = palette[i * 3 + 2] = (pl_uChar)i;
        material->ShadeType = PL_SHADE_NONE;
        material->Ambient[0] = material->Ambient[1] = material->Ambient[2] = 200;
        plMatInit(material);
        plMatMapToPal(material, palette, 0, 255);
        passed = check_hierarchy(root, material);
    }
    plObjDelete(root);
    plMatDelete(material);
    if (!passed) fputs("Scene hierarchy, ownership, or inherited pose changed.\n", stderr);
    return passed ? EXIT_SUCCESS : EXIT_FAILURE;
}
