/*
 * PSP Media Engine offload for OptiCraft Heritage using MIST (me-mist).
 *
 * Uses psp-media-engine-mist (MIST) by mcidclan (m-c/d, m-cid), MIT License:
 * https://github.com/mcidclan/psp-media-engine-safe-task
 *
 * Design guarantees:
 *  - Pure C, NO VFPU, NO sce* calls inside any ME task function.
 *  - All shared handoff structs are 64-byte aligned and cache-flushed.
 *  - Mandatory PPSSPP fallback: if meEasyMistRegisterTrigger fails or the
 *    startup probe task does not reply, all work runs on SC using the exact
 *    same shared C kernel functions.
 *  - Guarded by a PSP semaphore so audio and chunk-gen never contend on the
 *    single MIST trigger slot.
 *  - Skips ME during Sleep/Suspend (pspMeIsSuspended) and disables ME
 *    permanently if a task fails to finish or exceeds 50 ms.
 */

#ifdef PSP_PLATFORM

#include "PspMeOffload.h"

#include <pspkernel.h>
#include <psprtc.h>
#include <pspthreadman.h>
#include <stdint.h>
#include <string.h>

#include <me-mist/me-mist-easy.h>

#define ME_CMD_NONE         0
#define ME_CMD_PROBE        1
#define ME_CMD_AUDIO        2
#define ME_CMD_PERLIN       3
#define ME_CMD_FRUSTUM      4
#define ME_CMD_ZLIB_INFLATE 5
#define ME_CMD_ZLIB_DEFLATE 6
#define ME_CMD_BREEZE       7
#define ME_CMD_SKYLIGHT     8
#define ME_CMD_PERLIN3D     9
#define ME_CMD_BLOCKLIGHT   10
#define ME_CMD_CAVES        11
#define ME_CMD_RAVINES      12

#define ME_PROBE_MAGIC 0x5A5A5A5A

typedef struct PspMeZlibJob
{
    uint32_t inLen;
    uint32_t outCap;
    uint32_t outLen;
    int32_t  status;
    uint32_t pad[12];
    uint8_t  inBuf[PSP_ME_ZLIB_MAX_IN] __attribute__((aligned(64)));
    uint8_t  outBuf[PSP_ME_ZLIB_MAX_OUT] __attribute__((aligned(64)));
} __attribute__((aligned(64))) PspMeZlibJob;

typedef struct PspMePacket
{
    volatile int32_t cmd;
    volatile int32_t done;
    volatile uint32_t edramBytes;
    PspMeZlibJob* volatile zlibJob;
    int32_t pad[12];
    PspMeAudioJob audio __attribute__((aligned(64)));
    PspMePerlinJob perlin __attribute__((aligned(64)));
} __attribute__((aligned(64))) PspMePacket;

/* Single 64-byte aligned handoff packet in user game memory (ME cannot read kernel memory). */
static PspMePacket s_packet __attribute__((aligned(64)));
static PspMePerlinJob s_perlinStaging __attribute__((aligned(64)));
static PspMeZlibJob s_zlibJob __attribute__((aligned(64)));

static inline int isMeAddressable(const void* p)
{
    const uintptr_t addr = (uintptr_t)p;
    return addr >= 0x08800000u && addr < 0x0A000000u;
}

static inline int isMeRangeAddressable(const void* p, size_t bytes)
{
    if (!p || bytes == 0)
        return 0;
    const uintptr_t start = (uintptr_t)p;
    const uintptr_t end = start + (bytes - 1u);
    return start >= 0x08800000u && end >= start && end < 0x0A000000u;
}

static MistTrigger s_mistTrigger = {
    MIST_SYSCALL_INDEX_13,
    &s_packet
};

static volatile int s_meInitialized = 0;
static volatile int s_meAvailable = 0;
static uint32_t s_meEdramBytes = 0;
static int s_meInitStage = 0;
static int s_meInitErr = 0;
static uint32_t s_meProbeUs = 0;
static int s_meProbeStatus = 0;
static int s_meTableId = 0;
static SceUID s_meSema = -1;

static int readMeStatusKcall(void* param)
{
    (void)param;
    return (int)(*(volatile uint32_t*)0xbfc00700u);
}

static int readMeTableIdKcall(void* param)
{
    (void)param;
    return meCoreGetTableIdFromWitnessWord();
}
static int s_meActiveCmd = ME_CMD_NONE;
static uint64_t s_meSubmitTick = 0;
static PspMeStats s_meStats;

/* -------------------------------------------------------------------------- */
/* Pure C shared kernels (NO VFPU, NO sce* calls, NO C++)                     */
/* -------------------------------------------------------------------------- */

static void pspMeAudioMixKernelInternal(PspMeAudioJob* job, int onMe)
{
    /* Stack-local accumulator (4 KB) + output buffer (2 KB) stay inside ME L1/eDRAM
     * on both 2 MB Fat and 4 MB Slim models (zero uncached SDRAM RMW in the inner loop). */
    int32_t accum[PSP_ME_AUDIO_FRAMES * 2];
    int16_t localOut[PSP_ME_AUDIO_FRAMES * 2];
    int i, v;
    const int frames = job->frames;
    int16_t* out = job->outStereo;

    if (!out || frames <= 0 || frames > PSP_ME_AUDIO_FRAMES)
        return;

    for (i = 0; i < frames * 2; ++i)
        accum[i] = 0;

    for (v = 0; v < PSP_ME_AUDIO_MAX_VOICES; ++v)
    {
        PspMeAudioVoiceJob* voice = &job->voices[v];
        const int16_t* pcm;
        uint32_t maxFrames, idx, frac, stepI, stepF;
        int32_t gain;
        int ch;

        if (!voice->active || !voice->pcm || voice->frames == 0 || voice->gainFixed <= 0)
            continue;

        pcm = voice->pcm;
        maxFrames = voice->frames;
        idx = voice->frameIdx;
        frac = voice->frac16;
        stepI = voice->stepInt;
        stepF = voice->stepFrac16;
        gain = voice->gainFixed;
        ch = voice->channels;

        if (onMe)
        {
            const uint32_t frameBytes = (uint32_t)(ch > 0 ? ch : 1) * 2u;
            const uint32_t maxSpan = (stepI + (stepF ? 1u : 0u)) * (uint32_t)frames + 4u;
            const uint32_t endFrame = (idx + maxSpan < maxFrames) ? (idx + maxSpan) : maxFrames;
            const uintptr_t rawStart = (uintptr_t)pcm + (uintptr_t)idx * frameBytes;
            const uintptr_t rawEnd = (uintptr_t)pcm + (uintptr_t)endFrame * frameBytes;
            if (rawEnd > rawStart)
            {
                const uintptr_t alignedStart = rawStart & ~(uintptr_t)63u;
                const uint32_t alignedLen = (uint32_t)(((rawEnd - alignedStart) + 63u) & ~(uintptr_t)63u);
                meCoreDcacheInvalidateRange((void*)alignedStart, alignedLen);
            }
        }

        for (i = 0; i < frames; ++i)
        {
            int32_t l, r;
            uint32_t nextIdx;
            int32_t alpha;
            if (idx >= maxFrames)
            {
                voice->active = 0;
                break;
            }

            nextIdx = (idx + 1u < maxFrames) ? (idx + 1u) : idx;
            alpha = (int32_t)(frac >> 8);
            if (ch == 1)
            {
                const int32_t s0 = (int32_t)pcm[idx];
                const int32_t s1 = (int32_t)pcm[nextIdx];
                l = s0 + (((s1 - s0) * alpha) >> 8);
                r = l;
            }
            else
            {
                const uint32_t b0 = idx * (uint32_t)ch;
                const uint32_t b1 = nextIdx * (uint32_t)ch;
                const int32_t l0 = (int32_t)pcm[b0];
                const int32_t l1 = (int32_t)pcm[b1];
                const int32_t r0 = (int32_t)pcm[b0 + 1u];
                const int32_t r1 = (int32_t)pcm[b1 + 1u];
                l = l0 + (((l1 - l0) * alpha) >> 8);
                r = r0 + (((r1 - r0) * alpha) >> 8);
            }

            accum[i * 2 + 0] += (l * gain) >> 8;
            accum[i * 2 + 1] += (r * gain) >> 8;

            frac += stepF;
            idx += stepI + (frac >> 16);
            frac &= 0xFFFFu;
        }

        if (idx >= maxFrames)
            voice->active = 0;

        voice->frameIdx = idx;
        voice->frac16 = frac;
    }

    for (i = 0; i < frames * 2; ++i)
    {
        int32_t s = accum[i];
        if (s < -32768) s = -32768;
        else if (s > 32767) s = 32767;
        localOut[i] = (int16_t)s;
    }

    for (i = 0; i < frames * 2; ++i)
        out[i] = localOut[i];

    if (onMe)
        meCoreDcacheWritebackRange(out, (((uint32_t)(frames * 2) * 2u) + 63u) & ~63u);
}

void pspMeAudioMixKernel(PspMeAudioJob* job)
{
    pspMeAudioMixKernelInternal(job, 0);
}

typedef struct MeAxisSample
{
    int32_t cell;
    float fraction;
    float fadeValue;
} MeAxisSample;

/* DS-style Q16.16 axis-split fixed-point Perlin (from DsiHeightmapQ16.h).
 * Zero perm[] lookups and zero FPU ops inside the 16x16 inner loops;
 * octave-by-octave accumulation keeps working buffers under 4 KB in ME L1 cache. */
static const int8_t kGrad2CoefX[8] = { 1, -1,  1, -1,  1, -1,  0,  0 };
static const int8_t kGrad2CoefZ[8] = { 1,  1, -1, -1,  0,  0,  1, -1 };

typedef struct MeAxisQ16
{
    int32_t cell;
    int32_t fraction; /* Q16.16: 0..65535 */
    int32_t fade;     /* Q16.16: fade(fraction) */
} MeAxisQ16;

static inline int32_t meIfloor(float v)
{
    int32_t i = (int32_t)v;
    return v < (float)i ? i - 1 : i;
}

static inline int32_t meMulQ16(int32_t a, int32_t b)
{
    return (int32_t)(((int64_t)a * (int64_t)b) >> 16);
}

static inline int32_t meFadeQ16(int32_t t)
{
    const int32_t inner = meMulQ16(t, 6 * t - 15 * 65536) + 10 * 65536;
    const int32_t t2 = meMulQ16(t, t);
    const int32_t t3 = meMulQ16(t2, t);
    return meMulQ16(t3, inner);
}

static inline int32_t meLerpQ16(int32_t t, int32_t a, int32_t b)
{
    return a + meMulQ16(t, b - a);
}

static inline MeAxisQ16 mePrepareAxisQ16(float value)
{
    MeAxisQ16 a;
    const int32_t cell = meIfloor(value);
    int32_t frac = (int32_t)((value - (float)cell) * 65536.0f);
    if (frac < 0) frac = 0;
    else if (frac > 65535) frac = 65535;
    a.cell = cell & 255;
    a.fraction = frac;
    a.fade = meFadeQ16(frac);
    return a;
}

static inline void meCornerHashes(const uint8_t perm[512], int32_t xCell, int32_t zCell, int32_t h[4])
{
    const int32_t px0 = perm[xCell];
    const int32_t px1 = perm[xCell + 1];
    h[0] = perm[px0 + zCell];
    h[1] = perm[px1 + zCell];
    h[2] = perm[px0 + zCell + 1];
    h[3] = perm[px1 + zCell + 1];
}

static void meAccumOctaveQ16(const uint8_t perm[512],
                             const MeAxisQ16 axX[16],
                             const MeAxisQ16 axZ[16],
                             int32_t shift,
                             int32_t accum[256])
{
    int32_t gx[2][16][4];
    int32_t gz[2][16][4];
    uint8_t xGrp[16];
    uint8_t zGrp[16];
    int32_t xCells[2];
    int32_t zCells[2];
    int32_t lx, lz, g;

    xCells[0] = axX[0].cell;
    xCells[1] = axX[15].cell;
    zCells[0] = axZ[0].cell;
    zCells[1] = axZ[15].cell;

    for (lx = 0; lx < 16; ++lx)
        xGrp[lx] = (axX[lx].cell == xCells[0]) ? 0u : 1u;
    for (lz = 0; lz < 16; ++lz)
        zGrp[lz] = (axZ[lz].cell == zCells[0]) ? 0u : 1u;

    for (g = 0; g < 2; ++g)
    {
        if (g == 1 && zCells[1] == zCells[0])
            break;
        for (lx = 0; lx < 16; ++lx)
        {
            int32_t h[4];
            const int32_t f = axX[lx].fraction;
            const int32_t fm1 = f - 65536;
            meCornerHashes(perm, axX[lx].cell, zCells[g], h);
            gx[g][lx][0] = kGrad2CoefX[h[0] & 7] * f;
            gx[g][lx][1] = kGrad2CoefX[h[1] & 7] * fm1;
            gx[g][lx][2] = kGrad2CoefX[h[2] & 7] * f;
            gx[g][lx][3] = kGrad2CoefX[h[3] & 7] * fm1;
        }
    }

    for (g = 0; g < 2; ++g)
    {
        if (g == 1 && xCells[1] == xCells[0])
            break;
        for (lz = 0; lz < 16; ++lz)
        {
            int32_t h[4];
            const int32_t f = axZ[lz].fraction;
            const int32_t fm1 = f - 65536;
            meCornerHashes(perm, xCells[g], axZ[lz].cell, h);
            gz[g][lz][0] = kGrad2CoefZ[h[0] & 7] * f;
            gz[g][lz][1] = kGrad2CoefZ[h[1] & 7] * f;
            gz[g][lz][2] = kGrad2CoefZ[h[2] & 7] * fm1;
            gz[g][lz][3] = kGrad2CoefZ[h[3] & 7] * fm1;
        }
    }

    for (lx = 0; lx < 16; ++lx)
    {
        const int32_t fadeX = axX[lx].fade;
        const uint8_t xg = xGrp[lx];
        const int32_t* const gx0 = gx[0][lx];
        const int32_t* const gx1 = (zCells[1] == zCells[0]) ? gx[0][lx] : gx[1][lx];
        int32_t* const rowOut = &accum[lx * 16];

        for (lz = 0; lz < 16; ++lz)
        {
            const int32_t* const px = zGrp[lz] ? gx1 : gx0;
            const int32_t* const pz = gz[xg][lz];
            const int32_t aa = px[0] + pz[0];
            const int32_t ba = px[1] + pz[1];
            const int32_t ab = px[2] + pz[2];
            const int32_t bb = px[3] + pz[3];
            const int32_t x1 = meLerpQ16(fadeX, aa, ba);
            const int32_t x2 = meLerpQ16(fadeX, ab, bb);
            const int32_t val = meLerpQ16(axZ[lz].fade, x1, x2);
            rowOut[lz] += (shift > 0) ? (val >> shift) : val;
        }
    }
}

void pspMePerlinHeightmapKernel(PspMePerlinJob* job)
{
    uint8_t localPerm[512];
    int32_t localCont[256];
    int32_t localDetail[256];
    MeAxisQ16 axX[16];
    MeAxisQ16 axZ[16];
    int32_t k, axis, oct;
    const float baseX = (float)job->chunkBlockX + job->offX;
    const float baseZ = (float)job->chunkBlockZ + job->offZ;

    for (k = 0; k < 512; ++k)
        localPerm[k] = job->perm[k];
    for (k = 0; k < 256; ++k)
    {
        localCont[k] = 0;
        localDetail[k] = 0;
    }

    /* Continental: 4 octaves starting at scale 1/128 */
    for (oct = 0; oct < 4; ++oct)
    {
        const float scale = 0.0078125f * (float)(1 << oct);
        for (axis = 0; axis < 16; ++axis)
        {
            axX[axis] = mePrepareAxisQ16((baseX + (float)axis) * scale);
            axZ[axis] = mePrepareAxisQ16((baseZ + (float)axis) * scale);
        }
        meAccumOctaveQ16(localPerm, axX, axZ, oct, localCont);
    }

    /* Detail: 2 octaves starting at scale 1/32 + 100.0 */
    for (oct = 0; oct < 2; ++oct)
    {
        const float scale = 0.03125f * (float)(1 << oct);
        const float bias = 100.0f * (float)(1 << oct);
        for (axis = 0; axis < 16; ++axis)
        {
            axX[axis] = mePrepareAxisQ16((baseX + (float)axis) * scale + bias);
            axZ[axis] = mePrepareAxisQ16((baseZ + (float)axis) * scale + bias);
        }
        meAccumOctaveQ16(localPerm, axX, axZ, oct, localDetail);
    }

    for (k = 0; k < 256; ++k)
    {
        /* / 1.875 == * 34953 >> 16; / 1.5 == * 43691 >> 16 */
        const int32_t cQ16 = meMulQ16(localCont[k], 34953);
        const int32_t dQ16 = meMulQ16(localDetail[k], 43691);
        job->continental[k] = (float)cQ16 * (1.0f / 65536.0f);
        job->detail[k] = (float)dQ16 * (1.0f / 65536.0f);
    }
}

/* -------------------------------------------------------------------------- */
/* Initial chunk skylight + heightmap kernel (ME hardware + exact SC fallback)*/
/* -------------------------------------------------------------------------- */

typedef struct PspMeSkylightHeader
{
    int32_t  numSections;   /* 1..16 */
    int32_t  scanTop;       /* 1..255 */
    uint32_t secMask;       /* bit s = 1 if section s is present */
    uint32_t packedCount;   /* number of present sections */
    uint8_t  secToSlot[16]; /* packed slot 0..15 or 0xFF */
    uint8_t  pad[32];
} PspMeSkylightHeader; /* 64 bytes */

static void pspMeInitialSkylightKernel(int32_t numSections,
                                       int32_t scanTop,
                                       const uint8_t* const blockPtrs[16],
                                       uint8_t* const skyPtrs[16],
                                       const uint8_t opacity[256],
                                       int16_t outHeightMap[256],
                                       uint8_t outSectionDirty[16])
{
    uint8_t localOp[256];
    uint8_t colLight[256];
    int16_t localHeight[256];
    int32_t i, y, z, x;
    int32_t liveColumns = 0;

    for (i = 0; i < 256; ++i)
    {
        localOp[i] = opacity[i];
        colLight[i] = 0u;
        localHeight[i] = 0;
    }
    for (i = 0; i < 16; ++i)
        outSectionDirty[i] = 0u;

    /* Pass 1: Y-major heightmap scan (cache-friendly: 256 contiguous bytes per Y layer). */
    {
        int32_t remaining = 256;
        for (y = scanTop; y > 0 && remaining > 0; --y)
        {
            const int32_t by = y - 1;
            const int32_t sec = by >> 4;
            const uint8_t* const blk = (sec < numSections) ? blockPtrs[sec] : NULL;
            if (!blk)
                continue;
            const uint8_t* const layer = blk + ((by & 15) << 8);
            for (i = 0; i < 256; ++i)
            {
                if (localHeight[i] == 0 && localOp[layer[i]] != 0u)
                {
                    localHeight[i] = (int16_t)y;
                    --remaining;
                }
            }
        }
    }

    for (i = 0; i < 256; ++i)
        outHeightMap[i] = localHeight[i];

    /* Pass 2: Y-major skylight propagation matching Chunk::generateSkylightMap exactly. */
    for (y = scanTop; y > 0; --y)
    {
        const int32_t sec = y >> 4;
        const int32_t ly = y & 15;
        const uint8_t* const blk = (sec < numSections) ? blockPtrs[sec] : NULL;
        uint8_t* const sky = (sec < numSections) ? skyPtrs[sec] : NULL;
        const uint8_t* const blkLayer = blk ? (blk + (ly << 8)) : NULL;
        uint8_t* const skyLayer = sky ? (sky + (ly << 7)) : NULL;
        int32_t wroteLayer = 0;

        for (z = 0; z < 16; ++z)
        {
            const int32_t rowBase = z << 4;
            uint8_t* const skyRow = skyLayer ? (skyLayer + (z << 3)) : NULL;

            for (x = 0; x < 16; ++x)
            {
                const int32_t col = rowBase | x;
                const int32_t colH = localHeight[col];
                int32_t light = (int32_t)colLight[col];

                if (y == scanTop)
                {
                    const uint8_t op = blkLayer ? localOp[blkLayer[col]] : 0u;
                    light = 15 - (int32_t)op;
                    if (light < 0)
                        light = 0;
                    colLight[col] = (uint8_t)light;
                    if (light > 0)
                        ++liveColumns;
                    if (light > 0 && skyRow)
                    {
                        uint8_t* dst = &skyRow[x >> 1];
                        if ((x & 1) == 0)
                            *dst = (uint8_t)((*dst & 0xF0u) | (uint8_t)light);
                        else
                            *dst = (uint8_t)((*dst & 0x0Fu) | (uint8_t)(light << 4));
                        wroteLayer = 1;
                    }
                    if (y > colH - 1)
                        continue;
                }
                else if (y >= colH)
                {
                    if (light > 0 && skyRow)
                    {
                        uint8_t* dst = &skyRow[x >> 1];
                        if ((x & 1) == 0)
                            *dst = (uint8_t)((*dst & 0xF0u) | (uint8_t)light);
                        else
                            *dst = (uint8_t)((*dst & 0x0Fu) | (uint8_t)(light << 4));
                        wroteLayer = 1;
                    }
                    continue;
                }

                if (light <= 0)
                    continue;
                if (blkLayer)
                    light -= (int32_t)localOp[blkLayer[col]];
                if (light < 0)
                    light = 0;
                colLight[col] = (uint8_t)light;
                if (light <= 0)
                    --liveColumns;
                if (light > 0 && skyRow)
                {
                    uint8_t* dst = &skyRow[x >> 1];
                    if ((x & 1) == 0)
                        *dst = (uint8_t)((*dst & 0xF0u) | (uint8_t)light);
                    else
                        *dst = (uint8_t)((*dst & 0x0Fu) | (uint8_t)(light << 4));
                    wroteLayer = 1;
                }
            }
        }

        if (wroteLayer && sec < 16)
            outSectionDirty[sec] = 1u;

        if (liveColumns <= 0)
            break;
    }
}

/* -------------------------------------------------------------------------- */
/* Media Engine MIST dispatcher (executes on ME core)                         */
/* -------------------------------------------------------------------------- */

typedef struct PspMePerlin3DHeader
{
    int32_t sizeX;
    int32_t sizeY;
    int32_t sizeZ;
    int32_t octaveCount;
    int32_t pad[12];
} PspMePerlin3DHeader;

static inline int32_t mePerlin3DFloor(float v)
{
    int32_t i = (int32_t)v;
    return (v < (float)i) ? (i - 1) : i;
}

static inline float mePerlin3DLerp(float t, float a, float b)
{
    return a + t * (b - a);
}

static inline float mePerlin3DGrad2(int32_t hash, float x, float z)
{
    const int32_t j = hash & 0xf;
    const float d2 = (float)(1 - ((j & 8) >> 3)) * x;
    const float d3 = (j >= 4) ? ((j != 12 && j != 14) ? z : x) : 0.0f;
    return (((j & 1) != 0) ? -d2 : d2) + (((j & 2) != 0) ? -d3 : d3);
}

static inline float mePerlin3DGrad3(int32_t hash, float x, float y, float z)
{
    const int32_t j = hash & 0xf;
    const float d3 = (j >= 8) ? y : x;
    const float d4 = (j >= 4) ? ((j != 12 && j != 14) ? z : x) : y;
    return (((j & 1) != 0) ? -d3 : d3) + (((j & 2) != 0) ? -d4 : d4);
}

static void pspMePerlin3DKernel(const PspMePerlin3DHeader* hdr,
                                const PspMePerlin3DOctave* octs,
                                const uint8_t* permsFlat,
                                float* out)
{
    const int32_t sx = hdr->sizeX;
    const int32_t sy = hdr->sizeY;
    const int32_t sz = hdr->sizeZ;
    const int32_t nOct = hdr->octaveCount;
    const int32_t total = sx * sy * sz;
    int32_t idx, o;

    for (idx = 0; idx < total; ++idx)
        out[idx] = 0.0f;

    for (o = 0; o < nOct; ++o)
    {
        const PspMePerlin3DOctave* oct = &octs[o];
        const uint8_t* perm = permsFlat + ((uint32_t)o * 512u);
        const float baseX = oct->baseX;
        const float baseY = oct->baseY;
        const float baseZ = oct->baseZ;
        const float scaleX = oct->scaleX;
        const float scaleY = oct->scaleY;
        const float scaleZ = oct->scaleZ;
        const float invAmp = oct->invAmp;

        if (sy == 1)
        {
            int32_t outIdx = 0;
            int32_t ix, iz;
            for (ix = 0; ix < sx; ++ix)
            {
                const float dx = baseX + (float)ix * scaleX;
                const int32_t gx = mePerlin3DFloor(dx);
                const int32_t px = gx & 255;
                const float fx = dx - (float)gx;
                const float fadeX = fx * fx * fx * (fx * (fx * 6.0f - 15.0f) + 10.0f);
                const int32_t p0 = perm[px];
                const int32_t p1 = perm[px + 1];
                for (iz = 0; iz < sz; ++iz)
                {
                    const float dz = baseZ + (float)iz * scaleZ;
                    const int32_t gz = mePerlin3DFloor(dz);
                    const int32_t pz = gz & 255;
                    const float fz = dz - (float)gz;
                    const float fadeZ = fz * fz * fz * (fz * (fz * 6.0f - 15.0f) + 10.0f);
                    const int32_t j1 = (int32_t)perm[p0] + pz;
                    const int32_t l1 = (int32_t)perm[p1] + pz;
                    const float d9  = mePerlin3DLerp(fadeX, mePerlin3DGrad2(perm[j1], fx, fz),
                                                            mePerlin3DGrad3(perm[l1], fx - 1.0f, 0.0f, fz));
                    const float d11 = mePerlin3DLerp(fadeX, mePerlin3DGrad3(perm[j1 + 1], fx, 0.0f, fz - 1.0f),
                                                            mePerlin3DGrad3(perm[l1 + 1], fx - 1.0f, 0.0f, fz - 1.0f));
                    out[outIdx++] += mePerlin3DLerp(fadeZ, d9, d11) * invAmp;
                }
            }
        }
        else
        {
            int32_t outIdx = 0;
            int32_t lastPy = -1;
            float d13 = 0.0f, d15 = 0.0f, d16 = 0.0f, d18 = 0.0f;
            int32_t ix, iz, iy;
            for (ix = 0; ix < sx; ++ix)
            {
                const float dx = baseX + (float)ix * scaleX;
                const int32_t gx = mePerlin3DFloor(dx);
                const int32_t px = gx & 255;
                const float fx = dx - (float)gx;
                const float fadeX = fx * fx * fx * (fx * (fx * 6.0f - 15.0f) + 10.0f);
                const int32_t permX0 = perm[px];
                const int32_t permX1 = perm[px + 1];
                for (iz = 0; iz < sz; ++iz)
                {
                    const float dz = baseZ + (float)iz * scaleZ;
                    const int32_t gz = mePerlin3DFloor(dz);
                    const int32_t pz = gz & 255;
                    const float fz = dz - (float)gz;
                    const float fadeZ = fz * fz * fz * (fz * (fz * 6.0f - 15.0f) + 10.0f);
                    for (iy = 0; iy < sy; ++iy)
                    {
                        const float dy = baseY + (float)iy * scaleY;
                        const int32_t gy = mePerlin3DFloor(dy);
                        const int32_t py = gy & 255;
                        const float fy = dy - (float)gy;
                        const float fadeY = fy * fy * fy * (fy * (fy * 6.0f - 15.0f) + 10.0f);
                        if (iy == 0 || py != lastPy)
                        {
                            const int32_t j2 = permX0 + py;
                            const int32_t k2 = (int32_t)perm[j2] + pz;
                            const int32_t l2 = (int32_t)perm[j2 + 1] + pz;
                            const int32_t i3 = permX1 + py;
                            const int32_t k3 = (int32_t)perm[i3] + pz;
                            const int32_t l3 = (int32_t)perm[i3 + 1] + pz;
                            lastPy = py;
                            d13 = mePerlin3DLerp(fadeX, mePerlin3DGrad3(perm[k2], fx, fy, fz),
                                                        mePerlin3DGrad3(perm[k3], fx - 1.0f, fy, fz));
                            d15 = mePerlin3DLerp(fadeX, mePerlin3DGrad3(perm[l2], fx, fy - 1.0f, fz),
                                                        mePerlin3DGrad3(perm[l3], fx - 1.0f, fy - 1.0f, fz));
                            d16 = mePerlin3DLerp(fadeX, mePerlin3DGrad3(perm[k2 + 1], fx, fy, fz - 1.0f),
                                                        mePerlin3DGrad3(perm[k3 + 1], fx - 1.0f, fy, fz - 1.0f));
                            d18 = mePerlin3DLerp(fadeX, mePerlin3DGrad3(perm[l2 + 1], fx, fy - 1.0f, fz - 1.0f),
                                                        mePerlin3DGrad3(perm[l3 + 1], fx - 1.0f, fy - 1.0f, fz - 1.0f));
                        }
                        out[outIdx++] += mePerlin3DLerp(fadeZ,
                                                        mePerlin3DLerp(fadeY, d13, d15),
                                                        mePerlin3DLerp(fadeY, d16, d18)) * invAmp;
                    }
                }
            }
        }
    }
}



/* -------------------------------------------------------------------------- */
/* Pure-C MapGenCaves Kernel (zero libc/libm, zero alloc, zero VFPU)          */
/* -------------------------------------------------------------------------- */
typedef struct PspMeCavesHeader
{
    int64_t worldSeed;
    int64_t xMul;
    int64_t zMul;
    int32_t targetChunkX;
    int32_t targetChunkZ;
    int32_t sourceRange;
    int32_t range;
    int32_t caveRarity;
    int32_t pad[5]; /* total 64 bytes */
} PspMeCavesHeader;

typedef struct MeCaveNode
{
    uint64_t seed;
    float    x, y, z;
    float    width, yaw, pitch;
    int32_t  startStep, endStep;
    float    verticalScale;
} MeCaveNode;

static inline void meRandSetSeed(uint64_t* s, int64_t seed)
{
    *s = (((uint64_t)seed) ^ 0x5DEECE66DULL) & ((1ULL << 48) - 1ULL);
}

static inline uint32_t meRandNext(uint64_t* s, int bits)
{
    *s = (*s * 0x5DEECE66DULL + 0xBULL) & ((1ULL << 48) - 1ULL);
    return (uint32_t)(*s >> (48 - bits));
}

static int32_t meRandNextInt(uint64_t* s, int32_t bound)
{
    if (bound <= 0)
        return 0;
    if ((bound & -bound) == bound)
        return (int32_t)(((int64_t)bound * (int64_t)meRandNext(s, 31)) >> 31);
    int32_t bits, val;
    do
    {
        bits = (int32_t)meRandNext(s, 31);
        val = bits % bound;
    } while ((int32_t)((uint32_t)bits - (uint32_t)val + (uint32_t)(bound - 1)) < 0);
    return val;
}

static inline int64_t meRandNextLong(uint64_t* s)
{
    int64_t hi = (int64_t)(int32_t)meRandNext(s, 32);
    int64_t lo = (int64_t)(int32_t)meRandNext(s, 32);
    return (hi << 32) + lo;
}

static inline float meRandNextFloat(uint64_t* s)
{
    return (float)meRandNext(s, 24) * (1.0f / 16777216.0f);
}

static inline float meRandNextFloatDiffMul(uint64_t* s)
{
    const float a = meRandNextFloat(s);
    const float b = meRandNextFloat(s);
    const float c = meRandNextFloat(s);
    return (a - b) * c;
}

static inline int32_t meFloorF(float v)
{
    int32_t i = (int32_t)v;
    return (v < (float)i) ? (i - 1) : i;
}

static float meSinF(float x)
{
    const float kPi = 3.14159265358979323846f;
    const float kTwoPi = 6.28318530717958647692f;
    const float kHalfPi = 1.57079632679489661923f;
    const float kInvTwoPi = 0.15915494309189533577f;
    int32_t q = meFloorF((x + kPi) * kInvTwoPi);
    x -= (float)q * kTwoPi;
    if (x > kHalfPi)
        x = kPi - x;
    else if (x < -kHalfPi)
        x = -kPi - x;
    const float x2 = x * x;
    return x * (1.0f + x2 * (-0.16666667f + x2 * (0.008333334f - x2 * 0.0001984127f)));
}

static inline float meCosF(float x)
{
    return meSinF(x + 1.57079632679489661923f);
}

static void meCarveEllipsoid(uint8_t blocks[32768],
                             const uint8_t topBlocks[256],
                             int32_t chunkBlockX,
                             int32_t chunkBlockZ,
                             float chunkCenterX,
                             float chunkCenterZ,
                             float x, float y, float z,
                             float hRad, float vRad)
{
    if (x < chunkCenterX - 16.0f - hRad * 2.0f ||
        z < chunkCenterZ - 16.0f - hRad * 2.0f ||
        x > chunkCenterX + 16.0f + hRad * 2.0f ||
        z > chunkCenterZ + 16.0f + hRad * 2.0f)
        return;

    int32_t minX = meFloorF(x - hRad) - chunkBlockX - 1;
    int32_t maxX = meFloorF(x + hRad) - chunkBlockX + 1;
    int32_t minY = meFloorF(y - vRad) - 1;
    int32_t maxY = meFloorF(y + vRad) + 1;
    int32_t minZ = meFloorF(z - hRad) - chunkBlockZ - 1;
    int32_t maxZ = meFloorF(z + hRad) - chunkBlockZ + 1;
    if (minX < 0) minX = 0;
    if (maxX > 16) maxX = 16;
    if (minY < 1) minY = 1;
    if (maxY > 120) maxY = 120;
    if (minZ < 0) minZ = 0;
    if (maxZ > 16) maxZ = 16;

    int hitWater = 0;
    int32_t lx, lz, ly;
    for (lx = minX; !hitWater && lx < maxX; ++lx)
    {
        for (lz = minZ; !hitWater && lz < maxZ; ++lz)
        {
            for (ly = maxY + 1; !hitWater && ly >= minY - 1; --ly)
            {
                if (ly >= 0 && ly < 128)
                {
                    const uint8_t b = blocks[(lx * 16 + lz) * 128 + ly];
                    if (b == 8u || b == 9u)
                        hitWater = 1;
                    if (ly != minY - 1 && lx != minX && lx != maxX - 1 &&
                        lz != minZ && lz != maxZ - 1)
                        ly = minY;
                }
            }
        }
    }
    if (hitWater)
        return;

    const float invH = 1.0f / hRad;
    const float invV = 1.0f / vRad;
    for (lx = minX; lx < maxX; ++lx)
    {
        const float nx = ((float)(lx + chunkBlockX) + 0.5f - x) * invH;
        const float nx2 = nx * nx;
        for (lz = minZ; lz < maxZ; ++lz)
        {
            const float nz = ((float)(lz + chunkBlockZ) + 0.5f - z) * invH;
            const float nz2 = nz * nz;
            if (nx2 + nz2 >= 1.0f)
                continue;
            int32_t idx = (lx * 16 + lz) * 128 + maxY;
            int removedGrass = 0;
            for (ly = maxY - 1; ly >= minY; --ly)
            {
                const float ny = ((float)ly + 0.5f - y) * invV;
                if (ny > -0.7f && nx2 + ny * ny + nz2 < 1.0f)
                {
                    const uint8_t bid = blocks[idx];
                    if (bid == 2u)
                        removedGrass = 1;
                    if (bid == 1u || bid == 3u || bid == 2u)
                    {
                        if (ly < 10)
                            blocks[idx] = 10u;
                        else
                        {
                            blocks[idx] = 0u;
                            if (removedGrass && blocks[idx - 1] == 3u)
                                blocks[idx - 1] = topBlocks[lx * 16 + lz];
                        }
                    }
                }
                --idx;
            }
        }
    }
}

static void pspMeCavesKernel(const PspMeCavesHeader* hdr,
                             const uint8_t topBlocks[256],
                             uint8_t blocks[32768])
{
    const float kPi = 3.14159265358979323846f;
    const int64_t worldSeed = hdr->worldSeed;
    const int64_t xMul = hdr->xMul;
    const int64_t zMul = hdr->zMul;
    const int32_t targetChunkX = hdr->targetChunkX;
    const int32_t targetChunkZ = hdr->targetChunkZ;
    const int32_t sourceRange = hdr->sourceRange;
    const int32_t range = hdr->range;
    const int32_t caveRarity = hdr->caveRarity;
    const int32_t chunkBlockX = targetChunkX * 16;
    const int32_t chunkBlockZ = targetChunkZ * 16;
    const float chunkCenterX = (float)(chunkBlockX + 8);
    const float chunkCenterZ = (float)(chunkBlockZ + 8);
    const int32_t maxSteps = range * 16 - 16;

    MeCaveNode stack[8];
    int32_t sx, sz;

    for (sx = targetChunkX - sourceRange; sx <= targetChunkX + sourceRange; ++sx)
    {
        for (sz = targetChunkZ - sourceRange; sz <= targetChunkZ + sourceRange; ++sz)
        {
            const uint64_t srcSeed =
                ((uint64_t)((int64_t)sx * xMul)) ^
                ((uint64_t)((int64_t)sz * zMul)) ^
                ((uint64_t)worldSeed);
            uint64_t randState = 0u;
            meRandSetSeed(&randState, (int64_t)srcSeed);

            int32_t caveCount = meRandNextInt(&randState, meRandNextInt(&randState, meRandNextInt(&randState, 40) + 1) + 1);
            if (meRandNextInt(&randState, caveRarity) != 0)
                caveCount = 0;

            int32_t ci;
            for (ci = 0; ci < caveCount; ++ci)
            {
                const float startX = (float)(sx * 16 + meRandNextInt(&randState, 16));
                const float startY = (float)(meRandNextInt(&randState, meRandNextInt(&randState, 120) + 8));
                const float startZ = (float)(sz * 16 + meRandNextInt(&randState, 16));

                int32_t nodeCount = 1;
                if (meRandNextInt(&randState, 4) == 0)
                {
                    const int64_t largeSeed = meRandNextLong(&randState);
                    const float largeWidth = 1.0f + meRandNextFloat(&randState) * 6.0f;
                    uint64_t ns = 0u;
                    meRandSetSeed(&ns, largeSeed);
                    const int32_t endStep = maxSteps - meRandNextInt(&ns, maxSteps / 4);
                    const int32_t startStep = endStep / 2;
                    (void)meRandNextInt(&ns, endStep / 2);
                    (void)meRandNextInt(&ns, 6);
                    if (startStep < endStep && endStep > 0)
                    {
                        const float hRad = 1.5f + meSinF((float)startStep * kPi / (float)endStep) * largeWidth;
                        const float vRad = hRad * 0.5f;
                        meCarveEllipsoid(blocks, topBlocks, chunkBlockX, chunkBlockZ,
                                         chunkCenterX, chunkCenterZ,
                                         startX + 1.0f, startY, startZ, hRad, vRad);
                    }
                    nodeCount += meRandNextInt(&randState, 4);
                }

                int32_t ni;
                for (ni = 0; ni < nodeCount; ++ni)
                {
                    const float yaw = meRandNextFloat(&randState) * kPi * 2.0f;
                    const float pitch = (meRandNextFloat(&randState) - 0.5f) * 2.0f / 8.0f;
                    const float widthBase = meRandNextFloat(&randState);
                    float width = widthBase * 2.0f + meRandNextFloat(&randState);
                    if (meRandNextInt(&randState, 10) == 0)
                        width *= meRandNextFloat(&randState) * meRandNextFloat(&randState) * 3.0f + 1.0f;

                    const int64_t seed = meRandNextLong(&randState);
                    int32_t sp = 0;
                    stack[sp].seed = (uint64_t)seed;
                    stack[sp].x = startX;
                    stack[sp].y = startY;
                    stack[sp].z = startZ;
                    stack[sp].width = width;
                    stack[sp].yaw = yaw;
                    stack[sp].pitch = pitch;
                    stack[sp].startStep = 0;
                    stack[sp].endStep = 0;
                    stack[sp].verticalScale = 1.0f;
                    ++sp;

                    while (sp > 0)
                    {
                        MeCaveNode n = stack[--sp];
                        uint64_t ns = 0u;
                        meRandSetSeed(&ns, (int64_t)n.seed);
                        float yawVel = 0.0f;
                        float pitchVel = 0.0f;
                        int32_t endStep = n.endStep;
                        if (endStep <= 0)
                            endStep = maxSteps - meRandNextInt(&ns, maxSteps / 4);
                        int32_t startStep = n.startStep;
                        const int32_t branchStep = meRandNextInt(&ns, endStep / 2) + endStep / 4;
                        const int gentlePitch = (meRandNextInt(&ns, 6) == 0);
                        float x = n.x, y = n.y, z = n.z;
                        float curYaw = n.yaw, curPitch = n.pitch;
                        const float w = n.width;
                        const float vScale = n.verticalScale;
                        const float invEnd = (endStep > 0) ? (kPi / (float)endStep) : 0.0f;

                        for (; startStep < endStep; ++startStep)
                        {
                            const float hRad = 1.5f + meSinF((float)startStep * invEnd) * w;
                            const float vRad = hRad * vScale;
                            const float cosP = meCosF(curPitch);
                            const float sinP = meSinF(curPitch);
                            x += meCosF(curYaw) * cosP;
                            y += sinP;
                            z += meSinF(curYaw) * cosP;

                            curPitch *= gentlePitch ? 0.92f : 0.7f;
                            curPitch += pitchVel * 0.1f;
                            curYaw += yawVel * 0.1f;
                            pitchVel *= 0.9f;
                            yawVel *= 0.75f;
                            pitchVel += meRandNextFloatDiffMul(&ns) * 2.0f;
                            yawVel += meRandNextFloatDiffMul(&ns) * 4.0f;

                            if (startStep == branchStep && w > 1.0f && endStep > 0 && sp <= 6)
                            {
                                const int64_t lSeed = meRandNextLong(&ns);
                                const float lWidth = meRandNextFloat(&ns) * 0.5f + 0.5f;
                                stack[sp].seed = (uint64_t)lSeed;
                                stack[sp].x = x; stack[sp].y = y; stack[sp].z = z;
                                stack[sp].width = lWidth;
                                stack[sp].yaw = curYaw - kPi * 0.5f;
                                stack[sp].pitch = curPitch / 3.0f;
                                stack[sp].startStep = startStep;
                                stack[sp].endStep = endStep;
                                stack[sp].verticalScale = 1.0f;
                                ++sp;

                                const int64_t rSeed = meRandNextLong(&ns);
                                const float rWidth = meRandNextFloat(&ns) * 0.5f + 0.5f;
                                stack[sp].seed = (uint64_t)rSeed;
                                stack[sp].x = x; stack[sp].y = y; stack[sp].z = z;
                                stack[sp].width = rWidth;
                                stack[sp].yaw = curYaw + kPi * 0.5f;
                                stack[sp].pitch = curPitch / 3.0f;
                                stack[sp].startStep = startStep;
                                stack[sp].endStep = endStep;
                                stack[sp].verticalScale = 1.0f;
                                ++sp;
                                break;
                            }

                            if (meRandNextInt(&ns, 4) == 0)
                                continue;

                            const float dx = x - chunkCenterX;
                            const float dz = z - chunkCenterZ;
                            const float rem = (float)(endStep - startStep);
                            const float maxD = w + 2.0f + 16.0f;
                            if (dx * dx + dz * dz - rem * rem > maxD * maxD)
                                break;

                            meCarveEllipsoid(blocks, topBlocks, chunkBlockX, chunkBlockZ,
                                             chunkCenterX, chunkCenterZ,
                                             x, y, z, hRad, vRad);
                        }
                    }
                }
            }
        }
    }
}


/* -------------------------------------------------------------------------- */
/* Pure-C MapGenRavine Kernel (zero libc/libm, zero alloc, zero VFPU)         */
/* -------------------------------------------------------------------------- */
static void pspMeRavinesKernel(const PspMeCavesHeader* hdr,
                               const uint8_t topBlocks[256],
                               uint8_t blocks[32768])
{
    const float kPi = 3.14159265358979323846f;
    const int64_t worldSeed = hdr->worldSeed;
    const int64_t xMul = hdr->xMul;
    const int64_t zMul = hdr->zMul;
    const int32_t targetChunkX = hdr->targetChunkX;
    const int32_t targetChunkZ = hdr->targetChunkZ;
    const int32_t sourceRange = hdr->sourceRange;
    const int32_t range = hdr->range;
    const int32_t chunkBlockX = targetChunkX * 16;
    const int32_t chunkBlockZ = targetChunkZ * 16;
    const float centerX = (float)(chunkBlockX + 8);
    const float centerZ = (float)(chunkBlockZ + 8);
    const int32_t maxSteps = range * 16 - 16;
    float ravineShape[128];
    int32_t sx, sz;

    for (sx = targetChunkX - sourceRange; sx <= targetChunkX + sourceRange; ++sx)
    {
        for (sz = targetChunkZ - sourceRange; sz <= targetChunkZ + sourceRange; ++sz)
        {
            const uint64_t srcSeed =
                ((uint64_t)((int64_t)sx * xMul)) ^
                ((uint64_t)((int64_t)sz * zMul)) ^
                ((uint64_t)worldSeed);
            uint64_t randState = 0u;
            meRandSetSeed(&randState, (int64_t)srcSeed);

            if (meRandNextInt(&randState, 50) != 0)
                continue;

            float x = (float)(sx * 16 + meRandNextInt(&randState, 16));
            float y = (float)(meRandNextInt(&randState, meRandNextInt(&randState, 40) + 8) + 20);
            float z = (float)(sz * 16 + meRandNextInt(&randState, 16));
            float yaw = meRandNextFloat(&randState) * kPi * 2.0f;
            float pitch = (meRandNextFloat(&randState) - 0.5f) * 2.0f / 8.0f;
            const float widthBase = meRandNextFloat(&randState);
            const float width = (widthBase * 2.0f + meRandNextFloat(&randState)) * 2.0f;
            const int64_t rSeed = meRandNextLong(&randState);

            uint64_t rs = 0u;
            meRandSetSeed(&rs, rSeed);
            float yawVel = 0.0f;
            float pitchVel = 0.0f;
            const int32_t endStep = maxSteps - meRandNextInt(&rs, maxSteps / 4);
            int32_t startStep = 0;
            int32_t i;
            float shape = 1.0f;
            for (i = 0; i < 128; ++i)
            {
                if (i == 0 || meRandNextInt(&rs, 3) == 0)
                {
                    const float a = meRandNextFloat(&rs);
                    const float b = meRandNextFloat(&rs);
                    shape = 1.0f + a * b;
                }
                ravineShape[i] = shape * shape;
            }
            const float invEnd = (endStep > 0) ? (kPi / (float)endStep) : 0.0f;
            for (; startStep < endStep; ++startStep)
            {
                float hRad = 1.5f + meSinF((float)startStep * invEnd) * width;
                float vRad = hRad * 3.0f;
                hRad *= meRandNextFloat(&rs) * 0.25f + 0.75f;
                vRad *= meRandNextFloat(&rs) * 0.25f + 0.75f;

                const float cosP = meCosF(pitch);
                const float sinP = meSinF(pitch);
                x += meCosF(yaw) * cosP;
                y += sinP;
                z += meSinF(yaw) * cosP;
                pitch *= 0.7f;
                pitch += pitchVel * 0.05f;
                yaw += yawVel * 0.05f;
                pitchVel *= 0.8f;
                yawVel *= 0.5f;
                pitchVel += meRandNextFloatDiffMul(&rs) * 2.0f;
                yawVel += meRandNextFloatDiffMul(&rs) * 4.0f;

                if (meRandNextInt(&rs, 4) == 0)
                    continue;

                const float dx = x - centerX;
                const float dz = z - centerZ;
                const float rem = (float)(endStep - startStep);
                const float maxReach = width + 2.0f + 16.0f;
                if (dx * dx + dz * dz - rem * rem > maxReach * maxReach)
                    break;

                if (x < centerX - 16.0f - hRad * 2.0f ||
                    z < centerZ - 16.0f - hRad * 2.0f ||
                    x > centerX + 16.0f + hRad * 2.0f ||
                    z > centerZ + 16.0f + hRad * 2.0f)
                    continue;

                int32_t minX = meFloorF(x - hRad) - chunkBlockX - 1;
                int32_t maxX = meFloorF(x + hRad) - chunkBlockX + 1;
                int32_t minY = meFloorF(y - vRad) - 1;
                int32_t maxY = meFloorF(y + vRad) + 1;
                int32_t minZ = meFloorF(z - hRad) - chunkBlockZ - 1;
                int32_t maxZ = meFloorF(z + hRad) - chunkBlockZ + 1;
                if (minX < 0) minX = 0;
                if (maxX > 16) maxX = 16;
                if (minY < 1) minY = 1;
                if (maxY > 120) maxY = 120;
                if (minZ < 0) minZ = 0;
                if (maxZ > 16) maxZ = 16;

                int hitWater = 0;
                int32_t lx, lz, ly;
                for (lx = minX; !hitWater && lx < maxX; ++lx)
                {
                    for (lz = minZ; !hitWater && lz < maxZ; ++lz)
                    {
                        for (ly = maxY + 1; !hitWater && ly >= minY - 1; --ly)
                        {
                            if (ly >= 0 && ly < 128)
                            {
                                const uint8_t b = blocks[(lx * 16 + lz) * 128 + ly];
                                if (b == 8u || b == 9u)
                                    hitWater = 1;
                                if (ly != minY - 1 && lx != minX && lx != maxX - 1 &&
                                    lz != minZ && lz != maxZ - 1)
                                    ly = minY;
                            }
                        }
                    }
                }
                if (hitWater)
                    continue;

                const float invH = 1.0f / hRad;
                const float invV = 1.0f / vRad;
                for (lx = minX; lx < maxX; ++lx)
                {
                    const float nx = ((float)(lx + chunkBlockX) + 0.5f - x) * invH;
                    const float nx2 = nx * nx;
                    for (lz = minZ; lz < maxZ; ++lz)
                    {
                        const float nz = ((float)(lz + chunkBlockZ) + 0.5f - z) * invH;
                        const float hDistSq = nx2 + nz * nz;
                        if (hDistSq >= 1.0f)
                            continue;
                        int32_t idx = (lx * 16 + lz) * 128 + maxY;
                        int removedGrass = 0;
                        for (ly = maxY - 1; ly >= minY; --ly)
                        {
                            const float ny = ((float)ly + 0.5f - y) * invV;
                            if (hDistSq * ravineShape[ly] + ny * ny * (1.0f / 6.0f) < 1.0f)
                            {
                                const uint8_t bid = blocks[idx];
                                if (bid == 2u)
                                    removedGrass = 1;
                                if (bid == 1u || bid == 3u || bid == 2u)
                                {
                                    if (ly < 10)
                                        blocks[idx] = 10u;
                                    else
                                    {
                                        blocks[idx] = 0u;
                                        if (removedGrass && idx > 0 && blocks[idx - 1] == 3u)
                                            blocks[idx - 1] = topBlocks[lx * 16 + lz];
                                    }
                                }
                            }
                            --idx;
                        }
                    }
                }
            }
        }
    }
}

/* -------------------------------------------------------------------------- */
/* Pure-C Nether Block-Light Flood-Fill Kernel (zero alloc, zero VFPU)        */
/* -------------------------------------------------------------------------- */
static uint32_t pspMeBlockLightKernel(const uint8_t* blocks,
                                      const uint8_t* opacity,
                                      const uint8_t* emission,
                                      uint32_t darkWord,
                                      uint8_t* lightAt,
                                      uint16_t* queue)
{
    uint32_t* lightWords = (uint32_t*)lightAt;
    uint32_t head = 0u;
    uint32_t tail = 0u;
    uint32_t sectionLit = 0u;
    uint32_t wi;
    int col;

    for (wi = 0u; wi < 8192u; ++wi)
        lightWords[wi] = 0u;

    for (col = 0; col < 256; ++col)
    {
        const int x = col >> 4;
        const int z = col & 15;
        const uint8_t* column = blocks + (col << 7);
        int w;
        for (w = 0; w < 32; ++w)
        {
            const int baseY = w << 2;
            const uint8_t b0 = column[baseY + 0];
            const uint8_t b1 = column[baseY + 1];
            const uint8_t b2 = column[baseY + 2];
            const uint8_t b3 = column[baseY + 3];
            const uint32_t word = (uint32_t)b0 | ((uint32_t)b1 << 8) | ((uint32_t)b2 << 16) | ((uint32_t)b3 << 24);
            if (word == 0u || word == darkWord)
                continue;
            const uint8_t e0 = emission[b0];
            const uint8_t e1 = emission[b1];
            const uint8_t e2 = emission[b2];
            const uint8_t e3 = emission[b3];
            if ((e0 | e1 | e2 | e3) == 0u)
                continue;
            int k;
            for (k = 0; k < 4; ++k)
            {
                const uint8_t em = (k == 0) ? e0 : ((k == 1) ? e1 : ((k == 2) ? e2 : e3));
                if (em == 0u)
                    continue;
                const int y = baseY + k;
                const int cell = (y << 8) | (z << 4) | x;
                lightAt[cell] = em;
                sectionLit |= (1u << (y >> 4));
                if (em > 1u && (tail - head) < 32767u)
                {
                    if ((y < 127 && opacity[column[y + 1]] < em) ||
                        (y > 0   && opacity[column[y - 1]] < em) ||
                        (z < 15  && opacity[column[y + 128]] < em) ||
                        (z > 0   && opacity[column[y - 128]] < em) ||
                        (x < 15  && opacity[column[y + 2048]] < em) ||
                        (x > 0   && opacity[column[y - 2048]] < em))
                    {
                        queue[tail++ & 32767u] = (uint16_t)cell;
                    }
                }
            }
        }
    }

    if (sectionLit == 0u)
        return 0u;

    while (head != tail)
    {
        const uint32_t cell = queue[head++ & 32767u];
        const int at = (int)lightAt[cell];
        if (at <= 1)
            continue;
        const int below = at - 1;
        const int bx = (int)(cell & 15u);
        const int bz = (int)((cell >> 4) & 15u);
        const int by = (int)(cell >> 8);
        const uint8_t* block = blocks + ((bx << 11) | (bz << 7) | by);

        if (by > 0)
        {
            const uint32_t nb = cell - 256u;
            const int cur = (int)lightAt[nb];
            if (cur < below)
            {
                const int val = at - (int)opacity[block[-1]];
                if (val > cur)
                {
                    lightAt[nb] = (uint8_t)val;
                    sectionLit |= (1u << (nb >> 12));
                    if (val > 1 && (tail - head) < 32767u) queue[tail++ & 32767u] = (uint16_t)nb;
                }
            }
        }
        if (by < 127)
        {
            const uint32_t nb = cell + 256u;
            const int cur = (int)lightAt[nb];
            if (cur < below)
            {
                const int val = at - (int)opacity[block[1]];
                if (val > cur)
                {
                    lightAt[nb] = (uint8_t)val;
                    sectionLit |= (1u << (nb >> 12));
                    if (val > 1 && (tail - head) < 32767u) queue[tail++ & 32767u] = (uint16_t)nb;
                }
            }
        }
        if (bz > 0)
        {
            const uint32_t nb = cell - 16u;
            const int cur = (int)lightAt[nb];
            if (cur < below)
            {
                const int val = at - (int)opacity[block[-128]];
                if (val > cur)
                {
                    lightAt[nb] = (uint8_t)val;
                    sectionLit |= (1u << (nb >> 12));
                    if (val > 1 && (tail - head) < 32767u) queue[tail++ & 32767u] = (uint16_t)nb;
                }
            }
        }
        if (bz < 15)
        {
            const uint32_t nb = cell + 16u;
            const int cur = (int)lightAt[nb];
            if (cur < below)
            {
                const int val = at - (int)opacity[block[128]];
                if (val > cur)
                {
                    lightAt[nb] = (uint8_t)val;
                    sectionLit |= (1u << (nb >> 12));
                    if (val > 1 && (tail - head) < 32767u) queue[tail++ & 32767u] = (uint16_t)nb;
                }
            }
        }
        if (bx > 0)
        {
            const uint32_t nb = cell - 1u;
            const int cur = (int)lightAt[nb];
            if (cur < below)
            {
                const int val = at - (int)opacity[block[-2048]];
                if (val > cur)
                {
                    lightAt[nb] = (uint8_t)val;
                    sectionLit |= (1u << (nb >> 12));
                    if (val > 1 && (tail - head) < 32767u) queue[tail++ & 32767u] = (uint16_t)nb;
                }
            }
        }
        if (bx < 15)
        {
            const uint32_t nb = cell + 1u;
            const int cur = (int)lightAt[nb];
            if (cur < below)
            {
                const int val = at - (int)opacity[block[2048]];
                if (val > cur)
                {
                    lightAt[nb] = (uint8_t)val;
                    sectionLit |= (1u << (nb >> 12));
                    if (val > 1 && (tail - head) < 32767u) queue[tail++ & 32767u] = (uint16_t)nb;
                }
            }
        }
    }

    return sectionLit;
}

static int pspMeDispatchTask(int index, void* param)
{
    (void)index;
    if (param)
    {
        /* Exact official poc-easy-mist pattern: use param directly with
         * meCoreDcacheInvalidateRange / meCoreDcacheWritebackRange (no | 0x40000000). */
        PspMePacket* pkt = (PspMePacket*)param;
        meCoreDcacheInvalidateRange(pkt, 64);
        const int32_t cmd = pkt->cmd;

        if (cmd == ME_CMD_PROBE)
        {
            pkt->edramBytes = 0u;
            pkt->done = ME_PROBE_MAGIC;
            meCoreDcacheWritebackRange(pkt, 64);
        }
        else if (cmd == ME_CMD_AUDIO)
        {
            meCoreDcacheInvalidateRange(&pkt->audio, sizeof(PspMeAudioJob));
            pspMeAudioMixKernelInternal(&pkt->audio, 1);
            meCoreDcacheWritebackRange(pkt->audio.voices, sizeof(pkt->audio.voices));
            pkt->done = 1;
            meCoreDcacheWritebackRange(pkt, 64);
        }
        else if (cmd == ME_CMD_PERLIN)
        {
            meCoreDcacheInvalidateRange(&pkt->perlin, sizeof(PspMePerlinJob));
            pspMePerlinHeightmapKernel(&pkt->perlin);
            meCoreDcacheWritebackRange(pkt->perlin.continental,
                sizeof(pkt->perlin.continental) + sizeof(pkt->perlin.detail));
            pkt->done = 1;
            meCoreDcacheWritebackRange(pkt, 64);
        }
        else if (cmd == ME_CMD_ZLIB_INFLATE)
        {
            PspMeZlibJob* zj = pkt->zlibJob;
            if (zj)
            {
                meCoreDcacheInvalidateRange(zj, 64);
                const uint32_t inAligned = (zj->inLen + 63u) & ~63u;
                if (inAligned > 0u && inAligned <= PSP_ME_ZLIB_MAX_IN)
                    meCoreDcacheInvalidateRange(zj->inBuf, inAligned);
                uint32_t outBytes = 0u;
                zj->status = pspMeInflateZlibKernel(zj->inBuf, zj->inLen, zj->outBuf, zj->outCap, &outBytes);
                zj->outLen = outBytes;
                if (zj->status == 0 && outBytes > 0u && outBytes <= PSP_ME_ZLIB_MAX_OUT)
                {
                    const uint32_t outAligned = (outBytes + 63u) & ~63u;
                    meCoreDcacheWritebackRange(zj->outBuf, outAligned);
                }
                meCoreDcacheWritebackRange(zj, 64);
            }
            pkt->done = 1;
            meCoreDcacheWritebackRange(pkt, 64);
        }
        else if (cmd == ME_CMD_ZLIB_DEFLATE)
        {
            PspMeZlibJob* zj = pkt->zlibJob;
            if (zj)
            {
                /* Reuses s_zlibJob in reverse: outBuf (128 KB) = raw input, inBuf (32 KB) = compressed output. */
                meCoreDcacheInvalidateRange(zj, 64);
                const uint32_t inAligned = (zj->inLen + 63u) & ~63u;
                if (inAligned > 0u && inAligned <= PSP_ME_ZLIB_MAX_OUT)
                    meCoreDcacheInvalidateRange(zj->outBuf, inAligned);
                uint32_t outBytes = 0u;
                zj->status = pspMeDeflateZlibKernel(zj->outBuf, zj->inLen, zj->inBuf, zj->outCap, &outBytes);
                zj->outLen = outBytes;
                if (zj->status == 0 && outBytes > 0u && outBytes <= PSP_ME_ZLIB_MAX_IN)
                {
                    const uint32_t outAligned = (outBytes + 63u) & ~63u;
                    meCoreDcacheWritebackRange(zj->inBuf, outAligned);
                }
                meCoreDcacheWritebackRange(zj, 64);
            }
            pkt->done = 1;
            meCoreDcacheWritebackRange(pkt, 64);
        }
        else if (cmd == ME_CMD_BREEZE)
        {
            PspMeZlibJob* zj = pkt->zlibJob;
            if (zj)
            {
                meCoreDcacheInvalidateRange(zj->inBuf, sizeof(PspMeBreezeJob));
                pspMeBreezeChunkKernel((const PspMeBreezeJob*)zj->inBuf,
                                       zj->outBuf,
                                       zj->outBuf + 32768u,
                                       zj->outBuf + 33024u);
                meCoreDcacheWritebackRange(zj->outBuf, 33280u);
            }
            pkt->done = 1;
            meCoreDcacheWritebackRange(pkt, 64);
        }
        else if (cmd == ME_CMD_SKYLIGHT)
        {
            PspMeZlibJob* zj = pkt->zlibJob;
            if (zj)
            {
                const PspMeSkylightHeader* hdr = (const PspMeSkylightHeader*)zj->inBuf;
                const uint8_t* opacity = zj->inBuf + 64u;
                const uint8_t* blockPtrs[16];
                uint8_t* skyPtrs[16];
                int32_t s;
                uint32_t packed;

                meCoreDcacheInvalidateRange(zj->inBuf, 320u);
                packed = hdr->packedCount;
                if (packed > 16u)
                    packed = 16u;
                if (packed > 0u)
                {
                    meCoreDcacheInvalidateRange(zj->outBuf, packed * 4096u);
                    meCoreDcacheInvalidateRange(zj->outBuf + 65536u, packed * 2048u);
                }

                for (s = 0; s < 16; ++s)
                {
                    const uint8_t slot = hdr->secToSlot[s];
                    if (slot < packed)
                    {
                        blockPtrs[s] = zj->outBuf + ((uint32_t)slot * 4096u);
                        skyPtrs[s]   = zj->outBuf + 65536u + ((uint32_t)slot * 2048u);
                    }
                    else
                    {
                        blockPtrs[s] = NULL;
                        skyPtrs[s]   = NULL;
                    }
                }

                pspMeInitialSkylightKernel(hdr->numSections,
                                           hdr->scanTop,
                                           blockPtrs,
                                           skyPtrs,
                                           opacity,
                                           (int16_t*)(zj->outBuf + 98304u),
                                           zj->outBuf + 98816u);

                if (packed > 0u)
                    meCoreDcacheWritebackRange(zj->outBuf + 65536u, packed * 2048u);
                meCoreDcacheWritebackRange(zj->outBuf + 98304u, 576u);
            }
            pkt->done = 1;
            meCoreDcacheWritebackRange(pkt, 64);
        }
        else if (cmd == ME_CMD_PERLIN3D)
        {
            PspMeZlibJob* zj = pkt->zlibJob;
            if (zj)
            {
                const PspMePerlin3DHeader* hdr = (const PspMePerlin3DHeader*)zj->inBuf;
                meCoreDcacheInvalidateRange(zj->inBuf, 64u);
                {
                    const int32_t nOct = hdr->octaveCount;
                    const int32_t total = hdr->sizeX * hdr->sizeY * hdr->sizeZ;
                    if (nOct > 0 && nOct <= PSP_ME_PERLIN3D_MAX_OCTAVES &&
                        total > 0 && total <= PSP_ME_PERLIN3D_MAX_OUT)
                    {
                        const uint32_t inBytes = (576u + (uint32_t)nOct * 512u + 63u) & ~63u;
                        const uint32_t outBytes = ((uint32_t)total * 4u + 63u) & ~63u;
                        meCoreDcacheInvalidateRange(zj->inBuf + 64u, inBytes - 64u);
                        pspMePerlin3DKernel(hdr,
                                            (const PspMePerlin3DOctave*)(zj->inBuf + 64u),
                                            zj->inBuf + 576u,
                                            (float*)zj->outBuf);
                        meCoreDcacheWritebackRange(zj->outBuf, outBytes);
                    }
                }
            }
            pkt->done = 1;
            meCoreDcacheWritebackRange(pkt, 64);
        }
        else if (cmd == ME_CMD_BLOCKLIGHT)
        {
            PspMeZlibJob* zj = pkt->zlibJob;
            if (zj)
            {
                meCoreDcacheInvalidateRange(zj->inBuf, 576u);
                meCoreDcacheInvalidateRange(zj->outBuf, 32768u);
                uint32_t darkWord = 0u;
                const uint8_t* dwBytes = zj->inBuf + 512u;
                darkWord = (uint32_t)dwBytes[0] | ((uint32_t)dwBytes[1] << 8)
                         | ((uint32_t)dwBytes[2] << 16) | ((uint32_t)dwBytes[3] << 24);
                const uint32_t sectionLit = pspMeBlockLightKernel(
                    zj->outBuf,
                    zj->inBuf,
                    zj->inBuf + 256u,
                    darkWord,
                    zj->outBuf + 32768u,
                    (uint16_t*)(zj->outBuf + 65536u));
                uint8_t* resBytes = zj->inBuf + 516u;
                resBytes[0] = (uint8_t)(sectionLit & 0xFFu);
                resBytes[1] = (uint8_t)((sectionLit >> 8) & 0xFFu);
                resBytes[2] = (uint8_t)((sectionLit >> 16) & 0xFFu);
                resBytes[3] = (uint8_t)((sectionLit >> 24) & 0xFFu);
                meCoreDcacheWritebackRange(zj->inBuf + 512u, 64u);
                if (sectionLit != 0u)
                    meCoreDcacheWritebackRange(zj->outBuf + 32768u, 32768u);
            }
            pkt->done = 1;
            meCoreDcacheWritebackRange(pkt, 64);
        }
        else if (cmd == ME_CMD_CAVES)
        {
            PspMeZlibJob* zj = pkt->zlibJob;
            if (zj)
            {
                meCoreDcacheInvalidateRange(zj->inBuf, 320u);
                meCoreDcacheInvalidateRange(zj->outBuf, 32768u);
                pspMeCavesKernel((const PspMeCavesHeader*)zj->inBuf,
                                 zj->inBuf + 64u,
                                 zj->outBuf);
                meCoreDcacheWritebackRange(zj->outBuf, 32768u);
            }
            pkt->done = 1;
            meCoreDcacheWritebackRange(pkt, 64);
        }
        else if (cmd == ME_CMD_RAVINES)
        {
            PspMeZlibJob* zj = pkt->zlibJob;
            if (zj)
            {
                meCoreDcacheInvalidateRange(zj->inBuf, 320u);
                meCoreDcacheInvalidateRange(zj->outBuf, 32768u);
                pspMeRavinesKernel((const PspMeCavesHeader*)zj->inBuf,
                                   zj->inBuf + 64u,
                                   zj->outBuf);
                meCoreDcacheWritebackRange(zj->outBuf, 32768u);
            }
            pkt->done = 1;
            meCoreDcacheWritebackRange(pkt, 64);
        }
    }
    return meMistFinish();
}

/* -------------------------------------------------------------------------- */
/* Main-CPU (SC) wrappers                                                     */
/* -------------------------------------------------------------------------- */

static uint64_t meNowUs(void)
{
    uint64_t t = 0;
    sceRtcGetCurrentTick(&t);
    return t;
}

int pspMeInit(void)
{
    if (s_meInitialized)
        return s_meAvailable;
    s_meInitialized = 1;
    s_meAvailable = 0;

    if (s_meSema < 0)
        s_meSema = sceKernelCreateSema("OptiCraftME", 0, 1, 1, NULL);
    if (s_meSema < 0)
    {
        s_meInitStage = 1;
        s_meInitErr = s_meSema;
        return 0;
    }

    if (!isMeRangeAddressable(&s_packet, sizeof(s_packet)))
    {
        s_meInitStage = 2;
        s_meInitErr = -2;
        return 0;
    }

    memset(&s_packet, 0, sizeof(s_packet));
    const int err = meEasyMistRegisterTrigger(&s_mistTrigger, (u32)pspMeDispatchTask);
    if (err < 0)
    {
        s_meInitStage = 3;
        s_meInitErr = err;
        return 0;
    }
    s_meTableId = kCall(readMeTableIdKcall, CACHED_KERNEL_MASK, NULL);

    /* Mandatory 2-step startup probe: PPSSPP ignores ME execution, real PSP must reply twice. */
    int probeOk = 1;
    int attempt;
    for (attempt = 0; attempt < 2; ++attempt)
    {
        s_packet.cmd = ME_CMD_PROBE;
        s_packet.done = 0;
        sceKernelDcacheWritebackInvalidateRange(&s_packet, sizeof(s_packet));
        const uint32_t t0 = sceKernelGetSystemTimeLow();
        meEasyMistTriggerAndWait(&s_mistTrigger);
        /* Give ME up to 50ms to flush cache & publish done in case mistWait returned early. */
        int poll;
        for (poll = 0; poll < 50; ++poll)
        {
            sceKernelDcacheInvalidateRange(&s_packet, 64);
            if (s_packet.done == ME_PROBE_MAGIC)
                break;
            sceKernelDelayThread(1000);
        }
        s_meProbeUs = (uint32_t)(sceKernelGetSystemTimeLow() - t0);
        s_meProbeStatus = kCall(readMeStatusKcall, CACHED_KERNEL_MASK, NULL);
        sceKernelDcacheWritebackInvalidateRange(&s_packet, 64);
        sceKernelDcacheInvalidateRange(&s_packet, sizeof(s_packet));
        if (s_packet.done != ME_PROBE_MAGIC)
        {
            s_meInitStage = 4;
            s_meInitErr = s_packet.done;
            probeOk = 0;
            break;
        }
    }

    if (probeOk)
    {
        s_meInitStage = 5;
        s_meInitErr = 0;
        s_meAvailable = 1;
        s_meEdramBytes = pspMeIsSlimRam() ? (4u * 1024u * 1024u) : (2u * 1024u * 1024u);
    }

    return s_meAvailable;
}

void pspMeShutdown(void)
{
    s_meAvailable = 0;
    if (s_meSema >= 0)
    {
        sceKernelDeleteSema(s_meSema);
        s_meSema = -1;
    }
}

int pspMeIsAvailable(void)
{
    return s_meAvailable && !pspMeIsSuspended();
}

uint32_t pspMeEdramBytes(void)
{
    return s_meAvailable ? s_meEdramBytes : 0u;
}

int pspMeAudioSubmit(PspMeAudioJob* job)
{
    int v;
    if (!job || !s_meAvailable || pspMeIsSuspended() || s_meSema < 0)
        return 0;

    /* ME cannot address MEMSIZE=1 upper 32 MB (>= 0x0A000000); fall back to SC cleanly. */
    if (!job->outStereo || job->frames <= 0 || job->frames > PSP_ME_AUDIO_FRAMES)
        return 0;
    if (!isMeRangeAddressable(job->outStereo, (size_t)(job->frames * 2) * sizeof(int16_t)))
        return 0;
    for (v = 0; v < PSP_ME_AUDIO_MAX_VOICES; ++v)
    {
        const PspMeAudioVoiceJob* voice = &job->voices[v];
        if (!voice->active || !voice->pcm || voice->frames == 0 || voice->gainFixed <= 0)
            continue;
        const size_t ch = (voice->channels > 0) ? (size_t)voice->channels : 1u;
        const size_t pcmBytes = (size_t)voice->frames * ch * sizeof(int16_t);
        if (!isMeRangeAddressable(voice->pcm, pcmBytes))
            return 0;
    }

    if (sceKernelPollSema(s_meSema, 1) < 0)
        return 0;

    memcpy(&s_packet.audio, job, sizeof(PspMeAudioJob));
    s_packet.cmd = ME_CMD_AUDIO;
    s_packet.done = 0;
    s_meActiveCmd = ME_CMD_AUDIO;
    s_meSubmitTick = meNowUs();

    sceKernelDcacheWritebackInvalidateRange(&s_packet, 64);
    sceKernelDcacheWritebackInvalidateRange(&s_packet.audio, sizeof(PspMeAudioJob));
    if (job->outStereo && job->frames > 0)
    {
        /* outStereo is write-only on ME: invalidate without writing back stale samples over the bus. */
        sceKernelDcacheInvalidateRange(
            job->outStereo,
            (unsigned int)(job->frames * 2 * (int)sizeof(int16_t)));
    }

    meEasyMistTrigger(&s_mistTrigger);
    return 1;
}

void pspMeAudioCollect(PspMeAudioJob* job, int submittedToMe)
{
    if (!job)
        return;

    if (!submittedToMe)
    {
        const uint64_t t0 = meNowUs();
        pspMeAudioMixKernel(job);
        s_meStats.audioScCalls++;
        s_meStats.audioScUs += (meNowUs() - t0);
        return;
    }

    meEasyMistWait();
    sceKernelDcacheInvalidateRange(&s_packet, 64);
    sceKernelDcacheInvalidateRange(&s_packet.audio, sizeof(PspMeAudioJob));
    const uint64_t elapsedUs = meNowUs() - s_meSubmitTick;
    const int ok = (s_packet.done == 1) && (elapsedUs <= 50000ULL);
    if (ok)
    {
        s_meStats.audioMeCalls++;
        s_meStats.audioMeUs += elapsedUs;
        int v;
        if (job->outStereo && job->frames > 0)
        {
            sceKernelDcacheInvalidateRange(
                job->outStereo,
                (unsigned int)(job->frames * 2 * (int)sizeof(int16_t)));
        }
        for (v = 0; v < PSP_ME_AUDIO_MAX_VOICES; ++v)
        {
            job->voices[v].frameIdx = s_packet.audio.voices[v].frameIdx;
            job->voices[v].frac16 = s_packet.audio.voices[v].frac16;
            job->voices[v].active = s_packet.audio.voices[v].active;
        }
        s_meActiveCmd = ME_CMD_NONE;
        sceKernelSignalSema(s_meSema, 1);
    }
    else
    {
        s_meActiveCmd = ME_CMD_NONE;
        sceKernelSignalSema(s_meSema, 1);
        /* Watchdog tripped: disable ME permanently and compute safely on SC. */
        s_meStats.watchdogTrips++;
        s_meAvailable = 0;
        pspMeAudioMixKernel(job);
    }
}

int pspMePerlinBegin(const uint8_t perm[512], int32_t chunkBlockX, int32_t chunkBlockZ, float offX, float offZ)
{
    if (!perm)
        return 0;

    memcpy(s_perlinStaging.perm, perm, 512);
    s_perlinStaging.chunkBlockX = chunkBlockX;
    s_perlinStaging.chunkBlockZ = chunkBlockZ;
    s_perlinStaging.offX = offX;
    s_perlinStaging.offZ = offZ;

    if (!s_meAvailable || pspMeIsSuspended() || s_meSema < 0)
        return 0;

    if (sceKernelPollSema(s_meSema, 1) < 0)
    {
        s_meStats.busySkips++;
        return 0;
    }

    memcpy(&s_packet.perlin, &s_perlinStaging, sizeof(PspMePerlinJob));
    s_packet.cmd = ME_CMD_PERLIN;
    s_packet.done = 0;
    s_meActiveCmd = ME_CMD_PERLIN;
    s_meSubmitTick = meNowUs();

    /* Write back only the input header (perm + coords), invalidate write-only outputs to save bus bandwidth. */
    sceKernelDcacheWritebackInvalidateRange(&s_packet, 64);
    sceKernelDcacheWritebackInvalidateRange(&s_packet.perlin, 576);
    sceKernelDcacheInvalidateRange(s_packet.perlin.continental, sizeof(s_packet.perlin.continental) + sizeof(s_packet.perlin.detail));
    meEasyMistTrigger(&s_mistTrigger);
    return 1;
}

void pspMePerlinFinish(int submittedToMe, float outContinental[256], float outDetail[256])
{
    int ok = 0;
    if (submittedToMe)
    {
        meEasyMistWait();
        sceKernelDcacheInvalidateRange(&s_packet, 64);
        sceKernelDcacheInvalidateRange(s_packet.perlin.continental, sizeof(s_packet.perlin.continental) + sizeof(s_packet.perlin.detail));
        const uint64_t elapsedUs = meNowUs() - s_meSubmitTick;
        ok = (s_packet.done == 1) && (elapsedUs <= 50000ULL);
        if (ok)
        {
            s_meStats.perlinMeCalls++;
            s_meStats.perlinMeUs += elapsedUs;
            if (outContinental)
                memcpy(outContinental, s_packet.perlin.continental, 256 * sizeof(float));
            if (outDetail)
                memcpy(outDetail, s_packet.perlin.detail, 256 * sizeof(float));
        }
        s_meActiveCmd = ME_CMD_NONE;
        sceKernelSignalSema(s_meSema, 1);

        if (!ok)
        {
            s_meStats.watchdogTrips++;
            s_meAvailable = 0;
        }
    }

    if (!ok)
    {
        const uint64_t t0 = meNowUs();
        pspMePerlinHeightmapKernel(&s_perlinStaging);
        s_meStats.perlinScCalls++;
        s_meStats.perlinScUs += (meNowUs() - t0);
        if (outContinental)
            memcpy(outContinental, s_perlinStaging.continental, 256 * sizeof(float));
        if (outDetail)
            memcpy(outDetail, s_perlinStaging.detail, 256 * sizeof(float));
    }
}


void pspMeFrustumCullKernel(PspMeFrustumJob* job)
{
    /* Copy the 24 plane floats and camera position into ME registers/L1 stack
     * once so the box loop only performs sequential reads and byte writes. */
    float p[6][4];
    const float cx = job->camX;
    const float cy = job->camY;
    const float cz = job->camZ;
    const int32_t count = job->count;
    int32_t i, j;

    if (count <= 0 || count > PSP_ME_FRUSTUM_MAX_BOXES)
        return;

    for (j = 0; j < 6; ++j)
    {
        p[j][0] = job->planes[j][0];
        p[j][1] = job->planes[j][1];
        p[j][2] = job->planes[j][2];
        p[j][3] = job->planes[j][3];
    }

    for (i = 0; i < count; ++i)
    {
        const float minX = job->boxes[i].minX - cx;
        const float minY = job->boxes[i].minY - cy;
        const float minZ = job->boxes[i].minZ - cz;
        const float maxX = job->boxes[i].maxX - cx;
        const float maxY = job->boxes[i].maxY - cy;
        const float maxZ = job->boxes[i].maxZ - cz;
        uint8_t vis = 1u;

        for (j = 0; j < 6; ++j)
        {
            const float a = p[j][0];
            const float b = p[j][1];
            const float c = p[j][2];
            const float px = a > 0.0f ? maxX : minX;
            const float py = b > 0.0f ? maxY : minY;
            const float pz = c > 0.0f ? maxZ : minZ;
            if (a * px + b * py + c * pz + p[j][3] <= 0.0f)
            {
                vis = 0u;
                break;
            }
        }
        job->visible[i] = vis;
    }
}

int pspMeFrustumCull(const float planes[6][4], float camX, float camY, float camZ,
                     const PspMeFrustumBox* boxes, int32_t count, uint8_t* outVisible)
{
    /* Disabled on hardware: copying 12 KB + DcacheWritebackInvalidate + synchronous
     * wait costs 0.3-1.3 ms/frame and contends with ME audio/Perlin. Keep the ME
     * dedicated to audio mixing and Perlin chunk generation. */
    (void)planes; (void)camX; (void)camY; (void)camZ;
    (void)boxes; (void)count; (void)outVisible;
    return 0;
}


int pspMeZlibInflate(const uint8_t* src, uint32_t srcLen, uint8_t* dst, uint32_t dstCap, uint32_t* outLen)
{
    uint32_t inAligned;
    uint64_t t0;
    uint64_t elapsedUs;
    int ok = 0;

    if (!s_meAvailable || pspMeIsSuspended() || s_meSema < 0 || !src || !dst || !outLen)
        return 0;
    if (srcLen < 6u || srcLen > PSP_ME_ZLIB_MAX_IN || dstCap == 0u)
        return 0;
    if (!isMeRangeAddressable(&s_zlibJob, sizeof(s_zlibJob)))
        return 0;
    if (sceKernelPollSema(s_meSema, 1) < 0)
    {
        s_meStats.busySkips++;
        return 0;
    }

    memcpy(s_zlibJob.inBuf, src, srcLen);
    s_zlibJob.inLen = srcLen;
    s_zlibJob.outCap = (dstCap < PSP_ME_ZLIB_MAX_OUT) ? dstCap : PSP_ME_ZLIB_MAX_OUT;
    s_zlibJob.outLen = 0u;
    s_zlibJob.status = -1;

    s_packet.zlibJob = &s_zlibJob;
    s_packet.cmd = ME_CMD_ZLIB_INFLATE;
    s_packet.done = 0;

    inAligned = (srcLen + 63u) & ~63u;
    sceKernelDcacheWritebackInvalidateRange(&s_packet, 64);
    sceKernelDcacheWritebackInvalidateRange(&s_zlibJob, 64);
    sceKernelDcacheWritebackInvalidateRange(s_zlibJob.inBuf, inAligned);

    t0 = meNowUs();
    meEasyMistTriggerAndWait(&s_mistTrigger);
    elapsedUs = meNowUs() - t0;

    sceKernelDcacheInvalidateRange(&s_packet, 64);
    sceKernelDcacheInvalidateRange(&s_zlibJob, 64);

    if (s_packet.done != 1)
    {
        s_meStats.watchdogTrips++;
        s_meAvailable = 0;
    }
    else if (elapsedUs > 50000ULL)
    {
        s_meStats.watchdogTrips++;
        if (s_zlibJob.status == 0 && s_zlibJob.outLen <= dstCap)
        {
            const uint32_t outAligned = (s_zlibJob.outLen + 63u) & ~63u;
            if (outAligned > 0u)
                sceKernelDcacheInvalidateRange(s_zlibJob.outBuf, outAligned);
            memcpy(dst, s_zlibJob.outBuf, s_zlibJob.outLen);
            *outLen = s_zlibJob.outLen;
            ok = 1;
        }
    }
    else if (s_zlibJob.status == 0 && s_zlibJob.outLen <= dstCap)
    {
        const uint32_t outAligned = (s_zlibJob.outLen + 63u) & ~63u;
        if (outAligned > 0u)
            sceKernelDcacheInvalidateRange(s_zlibJob.outBuf, outAligned);
        memcpy(dst, s_zlibJob.outBuf, s_zlibJob.outLen);
        *outLen = s_zlibJob.outLen;
        s_meStats.zlibMeCalls++;
        s_meStats.zlibMeUs += elapsedUs;
        ok = 1;
    }

    s_packet.cmd = ME_CMD_NONE;
    s_packet.zlibJob = NULL;
    sceKernelSignalSema(s_meSema, 1);
    return ok;
}

int pspMeZlibDeflate(const uint8_t* src, uint32_t srcLen, uint8_t* dst, uint32_t dstCap, uint32_t* outLen)
{
    uint32_t inAligned;
    uint64_t t0;
    uint64_t elapsedUs;
    int ok = 0;

    if (!s_meAvailable || pspMeIsSuspended() || s_meSema < 0 || !src || !dst || !outLen)
        return 0;
    if (srcLen == 0u || srcLen > PSP_ME_ZLIB_MAX_OUT || dstCap < 10u)
        return 0;
    if (!isMeRangeAddressable(&s_zlibJob, sizeof(s_zlibJob)))
        return 0;
    if (sceKernelPollSema(s_meSema, 1) < 0)
    {
        s_meStats.busySkips++;
        return 0;
    }

    /* Reuse s_zlibJob in reverse: outBuf (128 KB) = raw input, inBuf (32 KB) = compressed output. */
    memcpy(s_zlibJob.outBuf, src, srcLen);
    s_zlibJob.inLen = srcLen;
    s_zlibJob.outCap = (dstCap < PSP_ME_ZLIB_MAX_IN) ? dstCap : PSP_ME_ZLIB_MAX_IN;
    s_zlibJob.outLen = 0u;
    s_zlibJob.status = -1;

    s_packet.zlibJob = &s_zlibJob;
    s_packet.cmd = ME_CMD_ZLIB_DEFLATE;
    s_packet.done = 0;

    inAligned = (srcLen + 63u) & ~63u;
    sceKernelDcacheWritebackInvalidateRange(&s_packet, 64);
    sceKernelDcacheWritebackInvalidateRange(&s_zlibJob, 64);
    sceKernelDcacheWritebackInvalidateRange(s_zlibJob.outBuf, inAligned);

    t0 = meNowUs();
    meEasyMistTriggerAndWait(&s_mistTrigger);
    elapsedUs = meNowUs() - t0;

    sceKernelDcacheInvalidateRange(&s_packet, 64);
    sceKernelDcacheInvalidateRange(&s_zlibJob, 64);

    if (s_packet.done != 1)
    {
        s_meStats.watchdogTrips++;
        s_meAvailable = 0;
    }
    else if (s_zlibJob.status == 0 && s_zlibJob.outLen > 0u && s_zlibJob.outLen <= dstCap)
    {
        const uint32_t outAligned = (s_zlibJob.outLen + 63u) & ~63u;
        if (outAligned > 0u)
            sceKernelDcacheInvalidateRange(s_zlibJob.inBuf, outAligned);
        memcpy(dst, s_zlibJob.inBuf, s_zlibJob.outLen);
        *outLen = s_zlibJob.outLen;
        s_meStats.zlibMeCalls++;
        s_meStats.zlibMeUs += elapsedUs;
        ok = 1;
        if (elapsedUs > 50000ULL)
            s_meStats.watchdogTrips++;
    }

    s_packet.cmd = ME_CMD_NONE;
    s_packet.zlibJob = NULL;
    sceKernelSignalSema(s_meSema, 1);
    return ok;
}

void pspMeGetAndResetStats(PspMeStats* out)
{
    if (out)
        memcpy(out, &s_meStats, sizeof(PspMeStats));
    memset(&s_meStats, 0, sizeof(PspMeStats));
}


void pspMeGetInitDiag(int* outStage, int* outErr, uint32_t* outPktAddr, uint32_t* outProbeUs, int* outMeStatus, int* outTableId)
{
    if (outStage) *outStage = s_meInitStage;
    if (outErr) *outErr = s_meInitErr;
    if (outPktAddr) *outPktAddr = (uint32_t)(uintptr_t)&s_packet;
    if (outProbeUs) *outProbeUs = s_meProbeUs;
    if (outMeStatus) *outMeStatus = s_meProbeStatus;
    if (outTableId) *outTableId = s_meTableId;
}


int pspMeBreezeTerrain(const PspMeBreezeJob* job,
                       uint8_t* outBlocks,
                       uint8_t* outBiomes,
                       uint8_t* outColTop)
{
    uint64_t t0;
    uint64_t elapsedUs;
    int ok = 0;

    if (!s_meAvailable || pspMeIsSuspended() || s_meSema < 0 || !job || !outBlocks || !outBiomes || !outColTop)
        return 0;
    if (!isMeRangeAddressable(&s_zlibJob, sizeof(s_zlibJob)))
        return 0;
    if (sceKernelPollSema(s_meSema, 1) < 0)
    {
        s_meStats.busySkips++;
        return 0;
    }

    memcpy(s_zlibJob.inBuf, job, sizeof(PspMeBreezeJob));
    s_packet.zlibJob = &s_zlibJob;
    s_packet.cmd = ME_CMD_BREEZE;
    s_packet.done = 0;

    sceKernelDcacheWritebackInvalidateRange(&s_packet, 64);
    sceKernelDcacheWritebackInvalidateRange(s_zlibJob.inBuf, sizeof(PspMeBreezeJob));
    sceKernelDcacheInvalidateRange(s_zlibJob.outBuf, 33280u);

    t0 = meNowUs();
    meEasyMistTriggerAndWait(&s_mistTrigger);
    elapsedUs = meNowUs() - t0;

    sceKernelDcacheInvalidateRange(&s_packet, 64);

    if (s_packet.done != 1)
    {
        s_meStats.watchdogTrips++;
        s_meAvailable = 0;
    }
    else
    {
        if (elapsedUs > 50000ULL)
            s_meStats.watchdogTrips++;
        sceKernelDcacheInvalidateRange(s_zlibJob.outBuf, 33280u);
        memcpy(outBlocks, s_zlibJob.outBuf, 32768u);
        memcpy(outBiomes, s_zlibJob.outBuf + 32768u, 256u);
        memcpy(outColTop, s_zlibJob.outBuf + 33024u, 256u);
        s_meStats.perlinMeCalls++;
        s_meStats.perlinMeUs += elapsedUs;
        ok = 1;
    }

    s_packet.cmd = ME_CMD_NONE;
    s_packet.zlibJob = NULL;
    sceKernelSignalSema(s_meSema, 1);
    return ok;
}


int pspMeInitialSkylight(int32_t numSections,
                         int32_t scanTop,
                         const uint8_t* const blockPtrs[16],
                         uint8_t* const skyPtrs[16],
                         const uint8_t opacity[256],
                         int16_t outHeightMap[256],
                         uint8_t outSectionDirty[16])
{
    int32_t s;
    uint32_t packed = 0u;
    uint32_t mask = 0u;

    if (numSections <= 0 || numSections > 16 || scanTop <= 0 || scanTop > 255 ||
        !blockPtrs || !skyPtrs || !opacity || !outHeightMap || !outSectionDirty)
        return 0;

    if (s_meAvailable && !pspMeIsSuspended() && s_meSema >= 0 &&
        isMeRangeAddressable(&s_zlibJob, sizeof(s_zlibJob)) &&
        sceKernelPollSema(s_meSema, 1) >= 0)
    {
        PspMeSkylightHeader* hdr = (PspMeSkylightHeader*)s_zlibJob.inBuf;
        uint64_t t0, elapsedUs;
        int ok = 0;

        memset(hdr, 0, sizeof(PspMeSkylightHeader));
        hdr->numSections = numSections;
        hdr->scanTop = scanTop;
        for (s = 0; s < 16; ++s)
        {
            if (s < numSections && blockPtrs[s] && skyPtrs[s])
            {
                hdr->secToSlot[s] = (uint8_t)packed;
                mask |= (1u << (uint32_t)s);
                memcpy(s_zlibJob.outBuf + (packed * 4096u), blockPtrs[s], 4096u);
                memcpy(s_zlibJob.outBuf + 65536u + (packed * 2048u), skyPtrs[s], 2048u);
                ++packed;
            }
            else
            {
                hdr->secToSlot[s] = 0xFFu;
            }
        }
        hdr->secMask = mask;
        hdr->packedCount = packed;
        memcpy(s_zlibJob.inBuf + 64u, opacity, 256u);

        s_packet.zlibJob = &s_zlibJob;
        s_packet.cmd = ME_CMD_SKYLIGHT;
        s_packet.done = 0;

        sceKernelDcacheWritebackInvalidateRange(&s_packet, 64);
        sceKernelDcacheWritebackInvalidateRange(s_zlibJob.inBuf, 320u);
        if (packed > 0u)
        {
            sceKernelDcacheWritebackInvalidateRange(s_zlibJob.outBuf, packed * 4096u);
            sceKernelDcacheWritebackInvalidateRange(s_zlibJob.outBuf + 65536u, packed * 2048u);
        }
        sceKernelDcacheInvalidateRange(s_zlibJob.outBuf + 98304u, 576u);

        t0 = meNowUs();
        meEasyMistTriggerAndWait(&s_mistTrigger);
        elapsedUs = meNowUs() - t0;

        sceKernelDcacheInvalidateRange(&s_packet, 64);

        if (s_packet.done != 1)
        {
            s_meStats.watchdogTrips++;
            s_meAvailable = 0;
        }
        else
        {
            if (elapsedUs > 50000ULL)
                s_meStats.watchdogTrips++;
            if (packed > 0u)
                sceKernelDcacheInvalidateRange(s_zlibJob.outBuf + 65536u, packed * 2048u);
            sceKernelDcacheInvalidateRange(s_zlibJob.outBuf + 98304u, 576u);

            for (s = 0; s < numSections; ++s)
            {
                const uint8_t slot = hdr->secToSlot[s];
                if (slot < packed && skyPtrs[s])
                    memcpy(skyPtrs[s], s_zlibJob.outBuf + 65536u + ((uint32_t)slot * 2048u), 2048u);
            }
            memcpy(outHeightMap, s_zlibJob.outBuf + 98304u, 512u);
            memcpy(outSectionDirty, s_zlibJob.outBuf + 98816u, 16u);

            s_meStats.perlinMeCalls++;
            s_meStats.perlinMeUs += elapsedUs;
            ok = 1;
        }

        s_packet.cmd = ME_CMD_NONE;
        s_packet.zlibJob = NULL;
        sceKernelSignalSema(s_meSema, 1);
        if (ok)
            return 1;
    }

    /* Fast pure-C SC fallback (zero memcpy, runs on PPSSPP or when ME is busy with audio). */
    pspMeInitialSkylightKernel(numSections, scanTop, blockPtrs, skyPtrs, opacity, outHeightMap, outSectionDirty);
    return 1;
}

int pspMePerlin3D(int32_t sizeX, int32_t sizeY, int32_t sizeZ,
                  int32_t octaveCount,
                  const PspMePerlin3DOctave* octaves,
                  const uint8_t* const* permPtrs,
                  float* outNoise)
{
    int32_t total, o;
    uint32_t inBytes, outBytes;
    PspMePerlin3DHeader* hdr;
    uint64_t t0, elapsedUs;
    int ok = 0;

    if (sizeX <= 0 || sizeY <= 0 || sizeZ <= 0 ||
        octaveCount <= 0 || octaveCount > PSP_ME_PERLIN3D_MAX_OCTAVES ||
        !octaves || !permPtrs || !outNoise)
        return 0;

    total = sizeX * sizeY * sizeZ;
    if (total <= 0 || total > PSP_ME_PERLIN3D_MAX_OUT)
        return 0;

    if (!s_meAvailable || pspMeIsSuspended() || s_meSema < 0 ||
        !isMeRangeAddressable(&s_zlibJob, sizeof(s_zlibJob)))
        return 0;

    if (sceKernelPollSema(s_meSema, 1) < 0)
    {
        s_meStats.busySkips++;
        return 0;
    }

    hdr = (PspMePerlin3DHeader*)s_zlibJob.inBuf;
    memset(hdr, 0, sizeof(PspMePerlin3DHeader));
    hdr->sizeX = sizeX;
    hdr->sizeY = sizeY;
    hdr->sizeZ = sizeZ;
    hdr->octaveCount = octaveCount;
    memcpy(s_zlibJob.inBuf + 64u, octaves, (size_t)octaveCount * sizeof(PspMePerlin3DOctave));
    for (o = 0; o < octaveCount; ++o)
        memcpy(s_zlibJob.inBuf + 576u + ((size_t)o * 512u), permPtrs[o], 512u);

    inBytes = (576u + (uint32_t)octaveCount * 512u + 63u) & ~63u;
    outBytes = ((uint32_t)total * 4u + 63u) & ~63u;

    s_packet.zlibJob = &s_zlibJob;
    s_packet.cmd = ME_CMD_PERLIN3D;
    s_packet.done = 0;

    sceKernelDcacheWritebackInvalidateRange(&s_packet, 64);
    sceKernelDcacheWritebackInvalidateRange(s_zlibJob.inBuf, inBytes);
    sceKernelDcacheInvalidateRange(s_zlibJob.outBuf, outBytes);

    t0 = meNowUs();
    meEasyMistTriggerAndWait(&s_mistTrigger);
    elapsedUs = meNowUs() - t0;

    sceKernelDcacheInvalidateRange(&s_packet, 64);

    if (s_packet.done != 1)
    {
        s_meStats.watchdogTrips++;
        s_meAvailable = 0;
    }
    else
    {
        if (elapsedUs > 50000ULL)
            s_meStats.watchdogTrips++;
        sceKernelDcacheInvalidateRange(s_zlibJob.outBuf, outBytes);
        memcpy(outNoise, s_zlibJob.outBuf, (size_t)total * sizeof(float));
        s_meStats.perlinMeCalls++;
        s_meStats.perlinMeUs += elapsedUs;
        ok = 1;
    }

    s_packet.cmd = ME_CMD_NONE;
    s_packet.zlibJob = NULL;
    sceKernelSignalSema(s_meSema, 1);
    return ok;
}


uint32_t pspMeNetherBlockLight(const uint8_t blocks[32768],
                               const uint8_t opacity[256],
                               const uint8_t emission[256],
                               uint32_t darkWord,
                               uint8_t outLight[32768])
{
    uint64_t t0;
    uint64_t elapsedUs;
    uint32_t sectionLit = 0xFFFFFFFFu;

    if (!blocks || !opacity || !emission || !outLight)
        return 0xFFFFFFFFu;
    if (!s_meAvailable || pspMeIsSuspended() || s_meSema < 0)
        return 0xFFFFFFFFu;
    if (!isMeRangeAddressable(&s_zlibJob, sizeof(s_zlibJob)))
        return 0xFFFFFFFFu;
    if (sceKernelPollSema(s_meSema, 1) < 0)
    {
        s_meStats.busySkips++;
        return 0xFFFFFFFFu;
    }

    memcpy(s_zlibJob.inBuf, opacity, 256u);
    memcpy(s_zlibJob.inBuf + 256u, emission, 256u);
    memcpy(s_zlibJob.inBuf + 512u, &darkWord, 4u);
    memset(s_zlibJob.inBuf + 516u, 0, 4u);
    memcpy(s_zlibJob.outBuf, blocks, 32768u);

    s_packet.zlibJob = &s_zlibJob;
    s_packet.cmd = ME_CMD_BLOCKLIGHT;
    s_packet.done = 0;

    sceKernelDcacheWritebackInvalidateRange(&s_packet, 64);
    sceKernelDcacheWritebackInvalidateRange(s_zlibJob.inBuf, 576u);
    sceKernelDcacheWritebackInvalidateRange(s_zlibJob.outBuf, 32768u);

    t0 = meNowUs();
    meEasyMistTriggerAndWait(&s_mistTrigger);
    elapsedUs = meNowUs() - t0;

    sceKernelDcacheInvalidateRange(&s_packet, 64);
    sceKernelDcacheInvalidateRange(s_zlibJob.inBuf + 512u, 64u);

    if (s_packet.done != 1)
    {
        s_meStats.watchdogTrips++;
        s_meAvailable = 0;
        sectionLit = 0xFFFFFFFFu;
    }
    else
    {
        if (elapsedUs > 50000ULL)
            s_meStats.watchdogTrips++;
        memcpy(&sectionLit, s_zlibJob.inBuf + 516u, 4u);
        if (sectionLit != 0u)
        {
            sceKernelDcacheInvalidateRange(s_zlibJob.outBuf + 32768u, 32768u);
            memcpy(outLight, s_zlibJob.outBuf + 32768u, 32768u);
        }
        s_meStats.perlinMeCalls++;
        s_meStats.perlinMeUs += elapsedUs;
    }

    s_packet.cmd = ME_CMD_NONE;
    s_packet.zlibJob = NULL;
    sceKernelSignalSema(s_meSema, 1);
    return sectionLit;
}


int pspMeGenerateCaves(int64_t worldSeed,
                       int64_t xMul,
                       int64_t zMul,
                       int32_t targetChunkX,
                       int32_t targetChunkZ,
                       int32_t sourceRange,
                       int32_t range,
                       int32_t caveRarity,
                       const uint8_t topBlocks[256],
                       uint8_t blocks[32768])
{
    PspMeCavesHeader* hdr;
    uint64_t t0;
    uint64_t elapsedUs;
    int ok = 0;

    if (!blocks || !topBlocks || sourceRange < 0 || sourceRange > 8 ||
        range <= 0 || range > 8 || caveRarity <= 0)
        return 0;
    if (!s_meAvailable || pspMeIsSuspended() || s_meSema < 0)
        return 0;
    if (!isMeRangeAddressable(&s_zlibJob, sizeof(s_zlibJob)))
        return 0;
    if (sceKernelPollSema(s_meSema, 1) < 0)
    {
        s_meStats.busySkips++;
        return 0;
    }

    hdr = (PspMeCavesHeader*)s_zlibJob.inBuf;
    memset(hdr, 0, sizeof(PspMeCavesHeader));
    hdr->worldSeed = worldSeed;
    hdr->xMul = xMul;
    hdr->zMul = zMul;
    hdr->targetChunkX = targetChunkX;
    hdr->targetChunkZ = targetChunkZ;
    hdr->sourceRange = sourceRange;
    hdr->range = range;
    hdr->caveRarity = caveRarity;
    memcpy(s_zlibJob.inBuf + 64u, topBlocks, 256u);
    memcpy(s_zlibJob.outBuf, blocks, 32768u);

    s_packet.zlibJob = &s_zlibJob;
    s_packet.cmd = ME_CMD_CAVES;
    s_packet.done = 0;

    sceKernelDcacheWritebackInvalidateRange(&s_packet, 64);
    sceKernelDcacheWritebackInvalidateRange(s_zlibJob.inBuf, 320u);
    sceKernelDcacheWritebackInvalidateRange(s_zlibJob.outBuf, 32768u);

    t0 = meNowUs();
    meEasyMistTriggerAndWait(&s_mistTrigger);
    elapsedUs = meNowUs() - t0;

    sceKernelDcacheInvalidateRange(&s_packet, 64);

    if (s_packet.done != 1)
    {
        s_meStats.watchdogTrips++;
        s_meAvailable = 0;
    }
    else
    {
        if (elapsedUs > 50000ULL)
            s_meStats.watchdogTrips++;
        sceKernelDcacheInvalidateRange(s_zlibJob.outBuf, 32768u);
        memcpy(blocks, s_zlibJob.outBuf, 32768u);
        s_meStats.perlinMeCalls++;
        s_meStats.perlinMeUs += elapsedUs;
        ok = 1;
    }

    s_packet.cmd = ME_CMD_NONE;
    s_packet.zlibJob = NULL;
    sceKernelSignalSema(s_meSema, 1);
    return ok;
}


int pspMeGenerateRavines(int64_t worldSeed,
                         int64_t xMul,
                         int64_t zMul,
                         int32_t targetChunkX,
                         int32_t targetChunkZ,
                         int32_t sourceRange,
                         int32_t range,
                         const uint8_t topBlocks[256],
                         uint8_t blocks[32768])
{
    PspMeCavesHeader* hdr;
    uint64_t t0;
    uint64_t elapsedUs;
    int ok = 0;

    if (!blocks || !topBlocks || sourceRange < 0 || sourceRange > 8 ||
        range <= 1 || range > 8)
        return 0;
    if (!s_meAvailable || pspMeIsSuspended() || s_meSema < 0)
        return 0;
    if (!isMeRangeAddressable(&s_zlibJob, sizeof(s_zlibJob)))
        return 0;
    if (sceKernelPollSema(s_meSema, 1) < 0)
    {
        s_meStats.busySkips++;
        return 0;
    }

    hdr = (PspMeCavesHeader*)s_zlibJob.inBuf;
    memset(hdr, 0, sizeof(PspMeCavesHeader));
    hdr->worldSeed = worldSeed;
    hdr->xMul = xMul;
    hdr->zMul = zMul;
    hdr->targetChunkX = targetChunkX;
    hdr->targetChunkZ = targetChunkZ;
    hdr->sourceRange = sourceRange;
    hdr->range = range;
    memcpy(s_zlibJob.inBuf + 64u, topBlocks, 256u);
    memcpy(s_zlibJob.outBuf, blocks, 32768u);

    s_packet.zlibJob = &s_zlibJob;
    s_packet.cmd = ME_CMD_RAVINES;
    s_packet.done = 0;

    sceKernelDcacheWritebackInvalidateRange(&s_packet, 64);
    sceKernelDcacheWritebackInvalidateRange(s_zlibJob.inBuf, 320u);
    sceKernelDcacheWritebackInvalidateRange(s_zlibJob.outBuf, 32768u);

    t0 = meNowUs();
    meEasyMistTriggerAndWait(&s_mistTrigger);
    elapsedUs = meNowUs() - t0;

    sceKernelDcacheInvalidateRange(&s_packet, 64);

    if (s_packet.done != 1)
    {
        s_meStats.watchdogTrips++;
        s_meAvailable = 0;
    }
    else
    {
        if (elapsedUs > 50000ULL)
            s_meStats.watchdogTrips++;
        sceKernelDcacheInvalidateRange(s_zlibJob.outBuf, 32768u);
        memcpy(blocks, s_zlibJob.outBuf, 32768u);
        s_meStats.perlinMeCalls++;
        s_meStats.perlinMeUs += elapsedUs;
        ok = 1;
    }

    s_packet.cmd = ME_CMD_NONE;
    s_packet.zlibJob = NULL;
    sceKernelSignalSema(s_meSema, 1);
    return ok;
}

#endif /* PSP_PLATFORM */
