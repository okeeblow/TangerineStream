/* Adapted for the standalone Plush library. */
/******************************************************************************
Plush Version 1.2
resource.c
Resource memory management functions
Copyright (C) 1996-2000, Justin Frankel and Nullsoft, Inc.
Copyright (C) 2024-2026, erysdren (it/its)
******************************************************************************/

#include "resource.h"
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/*
** 0 - no error
** 1 - not a valid resource pointer
** 2 - resource pointer was already freed
*/
#define PL_RESOURCE_ERROR_NONE (0)
#define PL_RESOURCE_ERROR_NOT_RESOURCE (1)
#define PL_RESOURCE_ERROR_DOUBLE_FREE (2)

static const size_t _plResAlign = 8;
static const size_t _plResMagic = 0xBEEFCAFE;

typedef struct _pl_Res {
	struct _pl_Res *Parent;
	struct _pl_Res *PrevSibling;
	struct _pl_Res *NextSibling;
	struct _pl_Res *Children;
	size_t Free;
	size_t Size;
	void *Original;
	size_t Magic;
	void (*release)(void *);
} pl_Res;

static int _plResUserToResource(void *user, pl_Res **res)
{
	pl_Res *_res;

	if (!user) {
		*res = NULL;
		return PL_RESOURCE_ERROR_NONE;
	}

	/* muahaha */
	_res = (pl_Res *)((uint8_t *)user - sizeof(pl_Res));
	if (_res->Magic != _plResMagic)
		return PL_RESOURCE_ERROR_NOT_RESOURCE;

	/* check if free */
	if (_res->Free != 0)
		return PL_RESOURCE_ERROR_DOUBLE_FREE;

	*res = _res;

	return PL_RESOURCE_ERROR_NONE;
}

void *plResCreate(void *parent, size_t size)
{
	int err;
	pl_Res *res;
	uint8_t *user, *original;
	size_t padding, total_size, alignment;

	/* calculate alignment */
	alignment = _plResAlign;
	if (alignment < sizeof(void *))
		alignment = sizeof(void *);

	/* calculate padding */
	padding = (alignment - (size % alignment));

	/* calculate total allocation size */
	if (alignment > (SIZE_MAX - sizeof(pl_Res)) / 2 ||
	    size > SIZE_MAX - sizeof(pl_Res) - alignment - padding)
		return NULL;
	total_size = size + alignment + sizeof(pl_Res) + padding;

	/* allocate resource */
	original = (uint8_t *)malloc(total_size);
	if (!original)
		return NULL;

	/* align user pointer */
	user = (uint8_t *)original + sizeof(pl_Res);
	user += alignment - (((size_t)user) % alignment);

	/* setup resource structure pointer */
	res = (pl_Res *)(user - sizeof(pl_Res));

	/* initialize the leader area to zero */
	memset(original, 0, user - (uint8_t *)original);

	/* setup fields */
	res->Magic = _plResMagic;
	res->Size = size;
	res->Original = (void *)original;
	res->Free = 0;
	res->Parent = NULL;
	res->Children = NULL;
	res->NextSibling = NULL;
	res->PrevSibling = NULL;

	/* add to parent */
	err = _plResUserToResource(parent, &res->Parent);
	if (err != PL_RESOURCE_ERROR_NONE) {
		free(original);
		return NULL;
	}

	if (res->Parent)
	{
		res->NextSibling = res->Parent->Children;
		if (res->Parent->Children)
			res->Parent->Children->PrevSibling = res;
		res->Parent->Children = res;
	}

	return (void *)user;
}

static int _plResRemoveParent(pl_Res *res)
{
	if (res->Parent && res->Parent->Children == res)
		res->Parent->Children = res->NextSibling;

	if (res->NextSibling)
		res->NextSibling->PrevSibling = res->PrevSibling;
	if (res->PrevSibling)
		res->PrevSibling->NextSibling = res->NextSibling;

	res->Parent = NULL;
	res->PrevSibling = NULL;
	res->NextSibling = NULL;

	return PL_RESOURCE_ERROR_NONE;
}

void *plResAddChild(void *parent, void *child)
{
	int err;
	pl_Res *resparent, *reschild;
	if (!parent || !child) return NULL;
	if ((err = _plResUserToResource(parent, &resparent)) != PL_RESOURCE_ERROR_NONE)
		return NULL;
	if ((err = _plResUserToResource(child, &reschild)) != PL_RESOURCE_ERROR_NONE)
		return NULL;
	{
		pl_Res *ancestor;
		for (ancestor = resparent; ancestor; ancestor = ancestor->Parent)
			if (ancestor == reschild) return NULL;
	}
	if ((err = _plResRemoveParent(reschild)) != PL_RESOURCE_ERROR_NONE)
		return NULL;
	reschild->Parent = resparent;
	reschild->NextSibling = resparent->Children;
	if (resparent->Children)
		resparent->Children->PrevSibling = reschild;
	resparent->Children = reschild;
	return child;
}

void *plResRemoveParent(void *user)
{
	int err;
	pl_Res *res;
	if (!user) return NULL;
	if ((err = _plResUserToResource(user, &res)) != PL_RESOURCE_ERROR_NONE)
		return NULL;
	if ((err = _plResRemoveParent(res)) != PL_RESOURCE_ERROR_NONE)
		return NULL;
	return user;
}

static int _plResDelete(pl_Res *res)
{
	pl_Res *child, *next;

	/* test for null */
	if (!res)
		return PL_RESOURCE_ERROR_NONE;

	/* check if already free */
	if (res->Free != 0)
		return PL_RESOURCE_ERROR_DOUBLE_FREE;

	if (res->release) res->release((uint8_t *)res + sizeof(pl_Res));

	/* free any children */
	child = res->Children;
	while (child)
	{
		next = child->NextSibling;
		_plResDelete(child);
		child = next;
	}

	res->Children = NULL;

	/* remove from any parent list */
	_plResRemoveParent(res);

	/* mark as free */
	res->Free = 1;

	/* finally free memory */
	free(res->Original);

	return PL_RESOURCE_ERROR_NONE;
}

void plResDelete(void *user)
{
	pl_Res *res;
	if (!user) return;
	if (_plResUserToResource(user, &res) != PL_RESOURCE_ERROR_NONE)
		return;
	_plResDelete(res);
}

void *plResStrDup(void *parent, const char *s)
{
	char *ret;
	size_t len;
	if (!s)
		return NULL;
	len = strlen(s);
	ret = plResCreate(parent, len + 1);
	if (!ret) return NULL;
	memcpy(ret, s, len + 1);
	return ret;
}

void *plResMemDup(void *parent, void *buf, size_t len)
{
	void *ret;
	if (!buf || !len)
		return NULL;
	ret = plResCreate(parent, len);
	if (!ret) return NULL;
	memcpy(ret, buf, len);
	return ret;
}

size_t plResSize(void *user)
{
	pl_Res *res;
	if (!user || _plResUserToResource(user, &res) != PL_RESOURCE_ERROR_NONE)
		return 0;
	return res->Size;
}

void plResSetRelease(void *user, void (*release)(void *))
{
	pl_Res *res;
	if (user && _plResUserToResource(user, &res) == PL_RESOURCE_ERROR_NONE)
		res->release = release;
}
