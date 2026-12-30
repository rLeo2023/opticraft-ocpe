#pragma once

#include "java/Type.h"

class Chunk;

#if PLATFORM_PSP
// Fast single-pass Nether chunk block-light flood (ported from OptiCraft DS/DSi
// DsiChunkBlockLight). Eliminates the multi-minute enqueueRelightChecks()
// tick stutters when exploring newly generated Nether chunks.
void pspFloodNetherChunkBlockLight(const byte_t *blocks, Chunk *chunk);
#endif
