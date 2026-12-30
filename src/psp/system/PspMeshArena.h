#pragma once

#include <cstddef>

// Dedicated 64-byte aligned arena for static terrain VBOs on PSP.
// Isolates frequent chunk-mesh alloc/free churn from newlib's general heap,
// eliminating heap fragmentation during long infinite-world sessions on both
// PSP-1000 Fat (32 MB) and PSP Slim (64 MB).
void *pspMeshArenaAlloc(std::size_t bytes);
bool pspMeshArenaFree(void *p);
std::size_t pspMeshArenaUsedBytes();
std::size_t pspMeshArenaSizeBytes();
std::size_t pspMeshArenaFreeBytes();
