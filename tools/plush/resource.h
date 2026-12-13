/* Resource ownership from erysdren's Plush fork. */
#ifndef PLUSH_RESOURCE_H
#define PLUSH_RESOURCE_H
#include <stddef.h>
#ifdef __cplusplus
extern "C" {
#endif
void *plResCreate(void *parent, size_t size);
void plResDelete(void *resource);
void *plResAddChild(void *parent, void *child);
void *plResRemoveParent(void *resource);
size_t plResSize(void *resource);
void *plResStrDup(void *parent, const char *text);
void *plResMemDup(void *parent, void *data, size_t size);
/* Run release before freeing a resource and its children. */
void plResSetRelease(void *resource, void (*release)(void *));
#ifdef __cplusplus
}
#endif
#endif
