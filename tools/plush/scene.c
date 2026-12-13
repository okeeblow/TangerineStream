/******************************************************************************
Plush Version 1.2
scene.c
Scene object control, adapted for the standalone Plush library
Copyright (C) 1996-2000, Justin Frankel and Nullsoft, Inc.
Copyright (C) 2024-2026, erysdren (it/its)
******************************************************************************/

#include "pl_scene.h"

void plSceneDelete(pl_SceneObject *o) {
  pl_SceneObject *child, *next;
  if (o) {
    plObjRemoveParent(o);
    child = o->Children;
    while (child)
    {
      next = child->NextSibling;
      plSceneDelete(child);
      child = next;
    }
    plResDelete(o);
  }
}

pl_SceneObject *plSceneCreate(pl_SceneObject *parent) {
  pl_SceneObject *o = plResCreate(NULL, sizeof(pl_SceneObject));
  if (!o) return NULL;
  memset(o,0,sizeof(pl_SceneObject));
  o->GenMatrix = 1;
  o->BackfaceCull = 1;
  o->Parent = NULL;
  o->NextSibling = NULL;
  o->Children = NULL;
  if (parent)
    plObjAddChild(parent, o);
  return o;
}

pl_SceneObject *plObjAddChild(pl_SceneObject *parent, pl_SceneObject *child)
{
	pl_SceneObject *ancestor;
	if (!child || !parent) return NULL;
	for (ancestor = parent; ancestor; ancestor = ancestor->Parent)
		if (ancestor == child) return NULL;
	plObjRemoveParent(child);
	child->Parent = parent;
	child->NextSibling = parent->Children;
	if (parent->Children)
		parent->Children->PrevSibling = child;
	parent->Children = child;
	return child;
}

pl_SceneObject *plObjRemoveParent(pl_SceneObject *o)
{
	if (o->Parent && o->Parent->Children == o)
		o->Parent->Children = o->NextSibling;

	if (o->NextSibling)
		o->NextSibling->PrevSibling = o->PrevSibling;
	if (o->PrevSibling)
		o->PrevSibling->NextSibling = o->NextSibling;
	o->Parent = NULL;
	o->PrevSibling = NULL;
	o->NextSibling = NULL;
	return o;
}

void plObjSetName(pl_SceneObject *o, const char *name)
{
	if (!o || !name)
		return;
	{
		const char *copy = plResStrDup(o, name);
		if (copy) {
			plResDelete((void *)o->Name);
			o->Name = copy;
		}
	}
}

int plObjEnumerate(pl_SceneObject *obj, int (*func)(pl_SceneObject *obj, void *user), void *user)
{
	pl_SceneObject *child = obj->Children;
	int r = 0;

	if (!func)
		return 0;

	r = func(obj, user);
	if (r != 0)
		return r;

	while (child)
	{
		pl_SceneObject *next = child->NextSibling;
		r = plObjEnumerate(child, func, user);
		if (r != 0)
			return r;
		child = next;
	}

	return r;
}

static int find_callback(pl_SceneObject *obj, void *user)
{
	void **in = (void **)user;

	if (!obj->Name)
		return 0;

	if (strcmp(obj->Name, (const char *)in[0]) == 0)
	{
		*(pl_SceneObject **)in[1] = obj;
		return 1;
	}

	return 0;
}

pl_SceneObject *plObjFind(pl_SceneObject *obj, const char *name)
{
	void *user[2];
	pl_SceneObject *r = NULL;
	user[0] = (void *)name;
	user[1] = (void *)&r;
	plObjEnumerate(obj, find_callback, user);
	return r;
}

pl_Mdl *plMdlCreate(pl_uInt32 vertices, pl_uInt32 faces) {
  return plObjCreate(vertices, faces);
}

void plMdlDelete(pl_Mdl *model) {
  plObjDelete(model);
}

void plMdlSetMat(pl_Mdl *model, pl_Mat *material) {
  plObjSetMat(model, material, 0);
}

/* The 3DS reader chains its meshes through child zero. Transfer those
   meshes to scene nodes without copying their vertices or face pointers. */
pl_SceneObject *plRead3DSScene(const char *path, pl_Mat *material) {
  pl_Mdl *mesh = plRead3DSObj(path, material);
  pl_SceneObject *root = NULL, *parent = NULL;
  while (mesh) {
    pl_Mdl *next = mesh->Children[0];
    pl_SceneObject *node = plSceneCreate(parent);
    if (!node) {
      plMdlDelete(mesh);
      plSceneDelete(root);
      return NULL;
    }
    mesh->Children[0] = NULL;
    node->Model = mesh;
    plResAddChild(node, mesh);
    if (!root) root = node;
    parent = node;
    mesh = next;
  }
  return root;
}
