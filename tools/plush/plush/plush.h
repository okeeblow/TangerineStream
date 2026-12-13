/* The scene API used by the Credits renderer. Include <plush.h> for the
   original object API. Both interfaces link to the same renderer. */
#ifndef PLUSH_SCENE_API_H
#define PLUSH_SCENE_API_H
#include "../pl_scene.h"
#include <stdbool.h>

#define plTextPutStr plSceneTextPutStr
#define pl_Obj pl_SceneObject
#define plObjCreate plSceneCreate
#define plObjDelete plSceneDelete
#define plRenderObj plRenderSceneObject
#define plRead3DSObj plRead3DSScene
#define plMdlCalcNormals plObjCalcNormals
#define plMdlFlipNormals plObjFlipNormals
#define plMdlTranslate plObjTranslate
#define plMdlStretch plObjStretch
#define plMdlScale plObjScale
#define plMdlClone plObjClone
#define plReadCOBMdl plReadCOBObj
#define plReadJAWMdl plReadJAWObj

#endif
