/* Scene object hierarchy adapted from erysdren/plush.
   Copyright (C) 2024-2026, erysdren (it/its). See license.txt. */
#ifndef PLUSH_SCENE_H
#define PLUSH_SCENE_H
#include "plush.h"
#include "resource.h"
#ifdef __cplusplus
extern "C" {
#endif

/* Primitive builders and mesh readers use the same geometry as classic Plush. */
typedef pl_Obj pl_Mdl;
typedef struct pl_SceneObject {
  const char *Name;                /* Identifier name */
  pl_Mdl *Model;                   /* Renderable mesh */
  struct pl_SceneObject *Parent;          /* Parent object */
  struct pl_SceneObject *PrevSibling;     /* Previous in linked list of siblings */
  struct pl_SceneObject *NextSibling;     /* Next in linked list of siblings */
  struct pl_SceneObject *Children;        /* First in linked list of children */
  pl_Bool BackfaceCull;               /* Are backfacing polys drawn? */
  pl_Bool BackfaceIllumination;       /* Illuminated by lights behind them? */
  pl_Bool GenMatrix;                  /* Generate Matrix from the following
                                         if set */
  float Xp, Yp, Zp, Xa, Ya, Za;    /* Position and rotation of object:
                                         Note: rotations are around
                                         X then Y then Z. Measured in degrees */
  float Matrix[16];                /* Transformation matrix */
  float RotMatrix[16];             /* Rotation only matrix (for normals) */
} pl_SceneObject;

pl_SceneObject *plSceneCreate(pl_SceneObject *parent);
void plSceneDelete(pl_SceneObject *object);
pl_SceneObject *plObjAddChild(pl_SceneObject *parent, pl_SceneObject *child);
pl_SceneObject *plObjRemoveParent(pl_SceneObject *child);
void plObjSetName(pl_SceneObject *object, const char *name);
int plObjEnumerate(pl_SceneObject *object, int (*visit)(pl_SceneObject *, void *), void *user);
pl_SceneObject *plObjFind(pl_SceneObject *object, const char *name);
void plRenderSceneObject(pl_SceneObject *object);
pl_SceneObject *plRead3DSScene(const char *path, pl_Mat *material);

void plSceneTextPutStr(pl_Cam *cam, pl_sInt x, pl_sInt y, pl_Float z,
                       pl_uChar color, const char *text);

pl_Mdl *plMdlCreate(pl_uInt32 vertices, pl_uInt32 faces);
void plMdlDelete(pl_Mdl *model);
void plMdlSetMat(pl_Mdl *model, pl_Mat *material);

#ifdef __cplusplus
}
#endif
#endif
