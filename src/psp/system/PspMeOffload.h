#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PSP_ME_AUDIO_FRAMES      512
#define PSP_ME_AUDIO_MAX_VOICES   13   /* 0 = music, 1..12 = SFX */
#define PSP_ME_FRUSTUM_MAX_BOXES  512
#define PSP_ME_ZLIB_MAX_IN       32768u
#define PSP_ME_ZLIB_MAX_OUT     131072u

typedef struct PspMeAudioVoiceJob
{
    const int16_t* pcm;
    uint32_t frames;
    uint32_t frameIdx;     /* integer frame index */
    uint32_t frac16;       /* 0..65535 fractional frame phase */
    uint32_t stepInt;      /* integer step per output frame */
    uint32_t stepFrac16;   /* fractional step (16-bit) per output frame */
    int32_t  gainFixed;    /* 0..256 */
    int16_t  channels;     /* 1 = mono, 2 = stereo */
    uint8_t  active;
    uint8_t  pad;
} PspMeAudioVoiceJob;

typedef struct PspMeAudioJob
{
    PspMeAudioVoiceJob voices[PSP_ME_AUDIO_MAX_VOICES];
    int16_t* outStereo;    /* points to aligned PSP_ME_AUDIO_FRAMES * 2 int16_t buffer */
    int32_t  frames;
    int32_t  pad[3];
} __attribute__((aligned(64))) PspMeAudioJob;

typedef struct PspMePerlinJob
{
    uint8_t  perm[512];
    int32_t  chunkBlockX;
    int32_t  chunkBlockZ;
    float    offX;
    float    offZ;
    float    continental[256];
    float    detail[256];
} __attribute__((aligned(64))) PspMePerlinJob;

/* Lifecycle (safe on both real PSP and PPSSPP; never crashes if ME is absent). */
int  pspMeInit(void);
void pspMeShutdown(void);
int      pspMeIsAvailable(void);
uint32_t pspMeEdramBytes(void); /* 4 MB on Slim, 2 MB on Fat, 0 if unavailable */

/* Implemented by PspBootstrap.cpp so ME never runs during Sleep/Suspend. */
int  pspMeIsSuspended(void);
int  pspMeIsSlimRam(void);

/* Shared pure-C kernels (used on ME hardware AND as exact SC fallback on PPSSPP). */
void pspMeAudioMixKernel(PspMeAudioJob* job);
void pspMePerlinHeightmapKernel(PspMePerlinJob* job);

/* Async double-buffered audio offload.
 * pspMeAudioSubmit returns 1 if dispatched to ME, 0 if caller should mix on SC.
 * pspMeAudioCollect waits for ME (if dispatched) and guarantees outStereo is filled. */
int  pspMeAudioSubmit(PspMeAudioJob* job);
void pspMeAudioCollect(PspMeAudioJob* job, int submittedToMe);

typedef struct PspMeFrustumBox
{
    float minX, minY, minZ;
    float maxX, maxY, maxZ;
} PspMeFrustumBox;

typedef struct PspMeFrustumJob
{
    float planes[6][4];   /* 96 bytes */
    float camX, camY, camZ; /* 12 bytes */
    int32_t count;        /* 4 bytes */
    int32_t pad[4];       /* 16 bytes -> header = 128 bytes (exact 2x64B) */
    PspMeFrustumBox boxes[PSP_ME_FRUSTUM_MAX_BOXES]; /* 12288 bytes (192x64B) */
    uint8_t visible[PSP_ME_FRUSTUM_MAX_BOXES];       /* 512 bytes (8x64B) */
} __attribute__((aligned(64))) PspMeFrustumJob;

typedef struct PspMeStats
{
    uint32_t audioMeCalls;
    uint32_t audioScCalls;
    uint64_t audioMeUs;
    uint64_t audioScUs;
    uint32_t perlinMeCalls;
    uint32_t perlinScCalls;
    uint64_t perlinMeUs;
    uint64_t perlinScUs;
    uint32_t frustumMeCalls;
    uint32_t frustumScCalls;
    uint64_t frustumMeUs;
    uint64_t frustumScUs;
    uint32_t zlibMeCalls;
    uint64_t zlibMeUs;
    uint32_t busySkips;
    uint32_t watchdogTrips;
} PspMeStats;

void pspMeGetAndResetStats(PspMeStats* out);
void pspMeGetInitDiag(int* outStage, int* outErr, uint32_t* outPktAddr, uint32_t* outProbeUs, int* outMeStatus, int* outTableId);

/* Pure-C frustum culling kernel + non-blocking ME dispatch.
 * Returns 1 if ME computed outVisible[0..count-1], 0 if caller should run SC fallback. */
void pspMeFrustumCullKernel(PspMeFrustumJob* job);
int  pspMeFrustumCull(const float planes[6][4], float camX, float camY, float camZ,
                      const PspMeFrustumBox* boxes, int32_t count, uint8_t* outVisible);

/* Async Perlin 2D heightmap offload for ChunkProviderGenerateLite.
 * pspMePerlinBegin returns 1 if dispatched to ME, 0 if caller runs on SC at Finish. */
int  pspMePerlinBegin(const uint8_t perm[512], int32_t chunkBlockX, int32_t chunkBlockZ, float offX, float offZ);
void pspMePerlinFinish(int submittedToMe, float outContinental[256], float outDetail[256]);

/* Pure-C RFC 1950/1951 zlib inflater + ME dispatch (falls back to SC libz on 0). */
int  pspMeInflateZlibKernel(const uint8_t* src, uint32_t srcLen, uint8_t* dst, uint32_t dstCap, uint32_t* outLen);
int  pspMeZlibInflate(const uint8_t* src, uint32_t srcLen, uint8_t* dst, uint32_t dstCap, uint32_t* outLen);
int  pspMeDeflateZlibKernel(const uint8_t* src, uint32_t srcLen, uint8_t* dst, uint32_t dstCap, uint32_t* outLen);
int  pspMeZlibDeflate(const uint8_t* src, uint32_t srcLen, uint8_t* dst, uint32_t dstCap, uint32_t* outLen);

typedef struct PspMeBreezeJob
{
    uint32_t continent[2];
    uint32_t temperature[2];
    uint32_t humidity[2];
    uint32_t height[4];
    uint32_t column;
    int32_t  chunkX;
    int32_t  chunkZ;
    uint8_t  sandId;
    uint8_t  sandstoneId;
    uint8_t  iceId;
    uint8_t  stoneId;
    uint8_t  waterId;
    uint8_t  bedrockId;
    uint8_t  pad0[6];
    uint8_t  biomeTop[32];
    uint8_t  biomeFiller[32];
} __attribute__((aligned(64))) PspMeBreezeJob;

/* Pure integer Breeze chunk terrain kernel (runs on ME hardware or SC fallback). */
void pspMeBreezeChunkKernel(const PspMeBreezeJob* job,
                            uint8_t* outBlocks,
                            uint8_t* outBiomes,
                            uint8_t* outColTop);

/* Offload a single DsiBreeze chunk generation to ME (returns 1 on ME success, 0 for SC fallback). */
int  pspMeBreezeTerrain(const PspMeBreezeJob* job,
                        uint8_t* outBlocks,
                        uint8_t* outBiomes,
                        uint8_t* outColTop);

/* Initial chunk skylight + heightmap computation (runs on ME hardware or exact SC fallback).
 * Returns 1 if computed (ME or fast SC kernel), 0 only on invalid arguments. */
int  pspMeInitialSkylight(int32_t numSections,
                          int32_t scanTop,
                          const uint8_t* const blockPtrs[16],
                          uint8_t* const skyPtrs[16],
                          const uint8_t opacity[256],
                          int16_t outHeightMap[256],
                          uint8_t outSectionDirty[16]);

#define PSP_ME_PERLIN3D_MAX_OCTAVES 16
#define PSP_ME_PERLIN3D_MAX_OUT     8192

typedef struct PspMePerlin3DOctave
{
    float baseX, baseY, baseZ;
    float scaleX, scaleY, scaleZ;
    float invAmp;
    float pad;
} PspMePerlin3DOctave;

/* Multi-octave 2D/3D Perlin noise offload (Overworld/Nether/End terrain & caves).
 * Returns 1 if computed on ME hardware, 0 if caller should run SC fallback. */
int  pspMePerlin3D(int32_t sizeX, int32_t sizeY, int32_t sizeZ,
                   int32_t octaveCount,
                   const PspMePerlin3DOctave* octaves,
                   const uint8_t* const* permPtrs,
                   float* outNoise);

/* Initial Nether chunk block-light flood-fill (runs on ME hardware, reuses s_zlibJob).
 * Returns bitmask of lit 16x16x16 sections (bits 0..7), or 0xFFFFFFFFu if ME is unavailable/busy. */
uint32_t pspMeNetherBlockLight(const uint8_t blocks[32768],
                               const uint8_t opacity[256],
                               const uint8_t emission[256],
                               uint32_t darkWord,
                               uint8_t outLight[32768]);

/* Pure-C MapGenCaves offload reusing s_zlibJob (0 KB extra .bss).
 * Returns 1 if ME carved caves into blocks[32768], 0 if caller should run SC fallback. */
int pspMeGenerateCaves(int64_t worldSeed,
                       int64_t xMul,
                       int64_t zMul,
                       int32_t targetChunkX,
                       int32_t targetChunkZ,
                       int32_t sourceRange,
                       int32_t range,
                       int32_t caveRarity,
                       const uint8_t topBlocks[256],
                       uint8_t blocks[32768]);

/* Pure-C MapGenRavine offload reusing s_zlibJob (0 KB extra .bss).
 * Returns 1 if ME carved ravines into blocks[32768], 0 if caller should run SC fallback. */
int pspMeGenerateRavines(int64_t worldSeed,
                         int64_t xMul,
                         int64_t zMul,
                         int32_t targetChunkX,
                         int32_t targetChunkZ,
                         int32_t sourceRange,
                         int32_t range,
                         const uint8_t topBlocks[256],
                         uint8_t blocks[32768]);

#ifdef __cplusplus
}
#endif
