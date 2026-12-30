#include "platform/RenderAPI.h"
#include "psp/system/PspBootstrap.h"
#include "psp/system/PspMeshArena.h"
#include "psp/system/PspMeOffload.h"

#if PLATFORM_PSP

#include <pspdisplay.h>
#include <pspge.h>
#include <pspgu.h>
#include <pspkernel.h>
#include <pspthreadman.h>
#include <psputils.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <malloc.h>
#include <vector>

namespace
{
// ── Screen & EDRAM layout (16-bit RGB565, leaves ~1.20 MB for swizzled textures) ──
constexpr int kScreenW = 480;
constexpr int kScreenH = 272;
constexpr int kBufW = 512;
constexpr int kFbSize = kBufW * kScreenH * 2; // 278,528 = 0x44000
constexpr std::size_t kTexVramOffset = static_cast<std::size_t>(kFbSize) * 3u; // 0x0CC000

// ── GE command + immediate vertex list (768 KB) ──
// Double-buffered GE command list (each 384 KB, 16-byte aligned).
alignas(16) static unsigned int s_geList[2][0x10000];
static int s_geListIdx = 0;
constexpr int kGeListBytes = static_cast<int>(sizeof(s_geList[0]));
constexpr int kGeListSafetyMargin = 32 * 1024;

static bool s_guInitialized = false;
static bool s_listActive = false;
static unsigned int s_lastSwapVcount = 0;
static bool s_lock30Fps = false;
static bool s_customScissorActive = false;
static int s_customScissor[4] = {0, 0, kScreenW, kScreenH};

// ── EDRAM base/size & VRAM check ──
static std::uintptr_t s_edramBase = 0;
static std::size_t s_edramSize = 0;

static inline bool isInVram(const void* ptr)
{
    if (!ptr || s_edramSize == 0)
        return false;
    const std::uintptr_t a = reinterpret_cast<std::uintptr_t>(ptr);
    return a >= s_edramBase && a < (s_edramBase + s_edramSize);
}

static inline void* uncachedPtr(void* ptr)
{
    return reinterpret_cast<void*>(reinterpret_cast<std::uintptr_t>(ptr) | 0x40000000u);
}

static inline void* geListUncached()
{
    return uncachedPtr(s_geList[s_geListIdx]);
}

// CRITICAL: Never call sceKernelDcacheWritebackRange on VRAM addresses.
static inline void flushForGe(const void* ptr, std::size_t bytes)
{
    if (ptr && bytes > 0 && !isInVram(ptr))
        sceKernelDcacheWritebackRange(ptr, static_cast<unsigned int>(bytes));
}

// ── Free-list EDRAM VRAM allocator (16-byte aligned, coalescing) ──
struct VramBlock
{
    std::size_t offset = 0;
    std::size_t size = 0;
    bool used = false;
};

static std::vector<VramBlock> s_vramBlocks;
static std::size_t s_vramPoolSize = 0;

static void vramInit()
{
    s_edramBase = reinterpret_cast<std::uintptr_t>(sceGeEdramGetAddr());
    s_edramSize = static_cast<std::size_t>(sceGeEdramGetSize());
    s_vramBlocks.clear();
    if (s_edramSize > kTexVramOffset)
    {
        s_vramPoolSize = (s_edramSize - kTexVramOffset) & ~static_cast<std::size_t>(15u);
        VramBlock b;
        b.offset = 0;
        b.size = s_vramPoolSize;
        b.used = false;
        s_vramBlocks.push_back(b);
    }
    else
    {
        s_vramPoolSize = 0;
    }
}

static void* vramAlloc(std::size_t bytes)
{
    if (bytes == 0 || s_vramPoolSize == 0)
        return nullptr;
    const std::size_t need = (bytes + 15u) & ~static_cast<std::size_t>(15u);
    for (std::size_t i = 0; i < s_vramBlocks.size(); ++i)
    {
        if (!s_vramBlocks[i].used && s_vramBlocks[i].size >= need)
        {
            const std::size_t off = s_vramBlocks[i].offset;
            const std::size_t rem = s_vramBlocks[i].size - need;
            s_vramBlocks[i].size = need;
            s_vramBlocks[i].used = true;
            if (rem >= 16u)
            {
                VramBlock tail;
                tail.offset = off + need;
                tail.size = rem;
                tail.used = false;
                s_vramBlocks.insert(s_vramBlocks.begin() + static_cast<std::ptrdiff_t>(i + 1), tail);
            }
            return reinterpret_cast<void*>(s_edramBase + kTexVramOffset + off);
        }
    }
    return nullptr;
}

static void vramFree(void* ptr)
{
    if (!ptr || s_vramPoolSize == 0)
        return;
    const std::uintptr_t addr = reinterpret_cast<std::uintptr_t>(ptr);
    const std::uintptr_t poolBase = s_edramBase + kTexVramOffset;
    if (addr < poolBase || addr >= poolBase + s_vramPoolSize)
        return;
    const std::size_t off = static_cast<std::size_t>(addr - poolBase);
    for (std::size_t i = 0; i < s_vramBlocks.size(); ++i)
    {
        if (s_vramBlocks[i].offset == off && s_vramBlocks[i].used)
        {
            s_vramBlocks[i].used = false;
            // Coalesce with next block
            if (i + 1 < s_vramBlocks.size() && !s_vramBlocks[i + 1].used)
            {
                s_vramBlocks[i].size += s_vramBlocks[i + 1].size;
                s_vramBlocks.erase(s_vramBlocks.begin() + static_cast<std::ptrdiff_t>(i + 1));
            }
            // Coalesce with previous block
            if (i > 0 && !s_vramBlocks[i - 1].used)
            {
                s_vramBlocks[i - 1].size += s_vramBlocks[i].size;
                s_vramBlocks.erase(s_vramBlocks.begin() + static_cast<std::ptrdiff_t>(i));
            }
            return;
        }
    }
}

// ── Deferred GPU frees (never free memory the GE may still be reading) ──
// ── Static VBO recycler (stops heap fragmentation from per-section mesh churn) ──
// Section meshes are rebuilt constantly with slightly different sizes. Rounding
// to size classes and recycling freed blocks keeps the same holes in use instead
// of carving the newlib heap into unusable slivers.
struct VboPoolEntry
{
    void* ptr;
    std::size_t cap;
};
static std::vector<VboPoolEntry> s_vboPool;
static std::size_t s_vboPoolBytes = 0;
constexpr std::size_t kVboPoolLimitBytes = 1024u * 1024u;
constexpr std::size_t kVboPoolMaxEntries = 128;

// Coarse power-of-two / stepped size classes keep newlib heap fragmentation minimal
// on 32 MB PSP Fat while aligning every VBO to 64-byte D-cache lines for GE DMA.
static inline std::size_t vboClassBytes(std::size_t n)
{
    if (n <= 1024u)  return 1024u;
    if (n <= 2048u)  return 2048u;
    if (n <= 4096u)  return 4096u;
    if (n <= 6144u)  return 6144u;
    if (n <= 8192u)  return 8192u;
    if (n <= 12288u) return 12288u;
    if (n <= 16384u) return 16384u;
    if (n <= 24576u) return 24576u;
    if (n <= 32768u) return 32768u;
    if (n <= 49152u) return 49152u;
    if (n <= 65536u) return 65536u;
    return (n + 16383u) & ~static_cast<std::size_t>(16383u);
}

static void vboPoolPurge()
{
    for (const VboPoolEntry& e : s_vboPool)
        std::free(e.ptr);
    s_vboPool.clear();
    s_vboPoolBytes = 0;
}

static void* vboAlloc(std::size_t byteSize)
{
    const std::size_t cap = vboClassBytes(byteSize);
    // Primary path: dedicated 64-byte aligned mesh arena (zero general-heap fragmentation).
    if (void* arenaPtr = pspMeshArenaAlloc(cap))
        return arenaPtr;
    int best = -1;
    for (std::size_t i = 0; i < s_vboPool.size(); ++i)
    {
        const std::size_t c = s_vboPool[i].cap;
        if (c >= cap && c <= cap + cap / 3u + 2048u &&
            (best < 0 || c < s_vboPool[static_cast<std::size_t>(best)].cap))
        {
            best = static_cast<int>(i);
            if (c == cap)
                break; // Exact size-class match
        }
    }
    if (best >= 0)
    {
        const VboPoolEntry e = s_vboPool[static_cast<std::size_t>(best)];
        s_vboPool[static_cast<std::size_t>(best)] = s_vboPool.back();
        s_vboPool.pop_back();
        s_vboPoolBytes -= e.cap;
        return e.ptr;
    }
    void* p = memalign(64, cap);
    if (!p && !s_vboPool.empty())
    {
        vboPoolPurge();
        p = memalign(64, cap);
    }
    return p;
}

static void vboRecycle(void* ptr, std::size_t byteSize)
{
    if (!ptr)
        return;
    // Arena-owned VBOs coalesce immediately with free neighbors inside PspMeshArena.
    if (pspMeshArenaFree(ptr))
        return;
    const std::size_t cap = vboClassBytes(byteSize);
    std::size_t limitBytes = PspBootstrap::isSlimRam() ? (896u * 1024u) : (192u * 1024u);
    // On 32 MB PSP Fat, dynamically shrink the pool under real heap pressure so we
    // keep fragmentation low during normal play while never triggering OOM.
    if (!PspBootstrap::isSlimRam())
    {
        const int freeKb = PspBootstrap::freeHeapKb();
        if (freeKb < 2200)
        {
            vboPoolPurge();
            std::free(ptr);
            return;
        }
        if (freeKb < 3200)
            limitBytes = 96u * 1024u;
    }
    if (s_vboPool.size() >= kVboPoolMaxEntries || s_vboPoolBytes + cap > limitBytes)
    {
        std::free(ptr);
        return;
    }
    s_vboPool.push_back(VboPoolEntry{ptr, cap});
    s_vboPoolBytes += cap;
}

struct DeferredFree
{
    void* ptr = nullptr;
    bool inVram = false;
    std::size_t vboBytes = 0; // non-zero: static VBO block, recycle instead of free
};
static std::vector<DeferredFree> s_deferredFrees;

static void scheduleFree(void* ptr, bool inVram)
{
    if (!ptr)
        return;
    s_deferredFrees.push_back(DeferredFree{ptr, inVram, 0});
}

static void scheduleFreeVbo(void* ptr, std::size_t byteSize)
{
    if (!ptr)
        return;
    s_deferredFrees.push_back(DeferredFree{ptr, false, byteSize ? byteSize : 1u});
}

static void drainDeferredFrees()
{
    for (const DeferredFree& df : s_deferredFrees)
    {
        if (df.inVram)
            vramFree(df.ptr);
        else if (df.vboBytes != 0)
            vboRecycle(df.ptr, df.vboBytes);
        else
            std::free(df.ptr);
    }
    s_deferredFrees.clear();
}

// ── Textures (swizzled in EDRAM VRAM with RAM fallback, zero shadow copy) ──
struct PspTexture
{
    static constexpr int kMaxMipLevels = 4; // level 0 + up to 3 mips (256->128->64->32)
    void* data = nullptr;
    std::size_t byteSize = 0;
    int srcW = 0;
    int srcH = 0;
    int potW = 0;
    int potH = 0;
    int tbw = 0;
    int psm = GU_PSM_4444;
    int minFilter = GU_NEAREST;
    int magFilter = GU_NEAREST;
    int wrapU = GU_REPEAT;
    int wrapV = GU_REPEAT;
    int mipCount = 0;
    void* mipData[kMaxMipLevels] = { nullptr, nullptr, nullptr, nullptr };
    int mipW[kMaxMipLevels] = { 0, 0, 0, 0 };
    int mipH[kMaxMipLevels] = { 0, 0, 0, 0 };
    int mipTbw[kMaxMipLevels] = { 0, 0, 0, 0 };
    bool inVram = false;
    bool swizzled = false;
    bool legacyGraded = false;
    bool inUse = false;
    bool valid = false;
};

static std::vector<PspTexture> s_textures;
static int s_boundTexId = 0;
static int s_appliedTexId = -1;
static bool s_appliedTex2D = false;
static int s_appliedMinFilter = -1;
static int s_appliedMagFilter = -1;
static int s_appliedWrapU = -1;
static int s_appliedWrapV = -1;

static unsigned int pspNextPot(unsigned int v)
{
    if (v <= 1u)
        return 1u;
    v--;
    v |= v >> 1;
    v |= v >> 2;
    v |= v >> 4;
    v |= v >> 8;
    v |= v >> 16;
    v++;
    if (v > 256u)
        v = 256u;
    return v;
}

static inline std::size_t swizzleOffset32(int x, int y, int tbw)
{
    const int rowBytes = tbw * 4;
    const int blocksPerRow = rowBytes >> 4;
    const int bx = (x * 4) >> 4;
    const int by = y >> 3;
    const int inBlockY = y & 7;
    const int inBlockX = (x * 4) & 15;
    return (static_cast<std::size_t>(by * blocksPerRow + bx) << 7) +
           static_cast<std::size_t>((inBlockY << 4) + inBlockX);
}

static inline unsigned short pack5650FromRgba(const unsigned char* p)
{
    return static_cast<unsigned short>(((p[0] >> 3) & 31u) | (((p[1] >> 2) & 63u) << 5) | (((p[2] >> 3) & 31u) << 11));
}

static inline unsigned short pack5551FromRgba(const unsigned char* p)
{
    return static_cast<unsigned short>(((p[0] >> 3) & 31u) | (((p[1] >> 3) & 31u) << 5) | (((p[2] >> 3) & 31u) << 10) | ((p[3] >= 128u) ? 0x8000u : 0u));
}

static inline unsigned short pack4444FromRgba(const unsigned char* p)
{
    return static_cast<unsigned short>(((p[0] >> 4) & 15u) | (((p[1] >> 4) & 15u) << 4) | (((p[2] >> 4) & 15u) << 8) | (((p[3] >> 4) & 15u) << 12));
}

static inline unsigned short packTexel16(int psm, const unsigned char* p)
{
    if (psm == GU_PSM_5650) return pack5650FromRgba(p);
    if (psm == GU_PSM_5551) return pack5551FromRgba(p);
    return pack4444FromRgba(p);
}

static inline void writeTexel16(unsigned char* dst, int x, int y, int tbw, bool swizzled, unsigned short val)
{
    if (!swizzled)
    {
        reinterpret_cast<unsigned short*>(dst)[static_cast<std::size_t>(y) * static_cast<std::size_t>(tbw) + static_cast<std::size_t>(x)] = val;
        return;
    }
    const int bx = x >> 3;
    const int by = y >> 3;
    const int blocksPerRow = tbw >> 3;
    unsigned short* blk = reinterpret_cast<unsigned short*>(dst + (static_cast<std::size_t>(by * blocksPerRow + bx) << 7));
    blk[((y & 7) << 3) + (x & 7)] = val;
}

// ── Per-frame draw stats (read by ClientProfilerBackend_PSP.cpp) ──
static unsigned int s_pspDrawCount = 0;
static unsigned int s_pspVertexCount = 0;
static unsigned int s_pspBindCount = 0;
static unsigned int s_diagFlushes = 0;

// ── Color helpers ──
static inline unsigned int packAbgr(float r, float g, float b, float a)
{
    auto toU8 = [](float v) -> unsigned int {
        if (v <= 0.0f) return 0u;
        if (v >= 1.0f) return 255u;
        return static_cast<unsigned int>(v * 255.0f + 0.5f);
    };
    return toU8(r) | (toU8(g) << 8) | (toU8(b) << 16) | (toU8(a) << 24);
}

static inline unsigned short pack565FromAbgr(unsigned int abgr)
{
    const unsigned int r = abgr & 0xFFu;
    const unsigned int g = (abgr >> 8) & 0xFFu;
    const unsigned int b = (abgr >> 16) & 0xFFu;
    return static_cast<unsigned short>(((r >> 3) & 31u) | (((g >> 2) & 63u) << 5) | (((b >> 3) & 31u) << 11));
}

static inline unsigned int unpack565ToAbgr(unsigned short c)
{
    const unsigned int r = (c & 31u);
    const unsigned int g = (c >> 5) & 63u;
    const unsigned int b = (c >> 11) & 31u;
    const unsigned int r8 = (r << 3) | (r >> 2);
    const unsigned int g8 = (g << 2) | (g >> 4);
    const unsigned int b8 = (b << 3) | (b >> 2);
    return 0xFF000000u | (b8 << 16) | (g8 << 8) | r8;
}

// ── OpenGL-exact column-major 4x4 matrix stacks ──
struct alignas(16) Mat4f
{
    float m[16];
};

static inline Mat4f matIdentity()
{
    Mat4f r{};
    r.m[0] = r.m[5] = r.m[10] = r.m[15] = 1.0f;
    return r;
}

static inline Mat4f matMul(const Mat4f& a, const Mat4f& b)
{
    Mat4f out;
    __asm__ volatile(
        "ulv.q    C000.q,  0(%1)\n"
        "ulv.q    C010.q, 16(%1)\n"
        "ulv.q    C020.q, 32(%1)\n"
        "ulv.q    C030.q, 48(%1)\n"
        "ulv.q    C100.q,  0(%2)\n"
        "ulv.q    C110.q, 16(%2)\n"
        "ulv.q    C120.q, 32(%2)\n"
        "ulv.q    C130.q, 48(%2)\n"
        "vmmul.q M200.q, M000.q, M100.q\n"
        "usv.q    C200.q,  0(%0)\n"
        "usv.q    C210.q, 16(%0)\n"
        "usv.q    C220.q, 32(%0)\n"
        "usv.q    C230.q, 48(%0)\n"
        :
        : "r"(out.m), "r"(a.m), "r"(b.m)
        : "memory"
    );
    return out;
}

static inline bool matIsIdentity(const Mat4f& a)
{
    static const float id[16] = {
        1, 0, 0, 0,
        0, 1, 0, 0,
        0, 0, 1, 0,
        0, 0, 0, 1
    };
    for (int i = 0; i < 16; ++i)
    {
        if (std::fabs(a.m[i] - id[i]) > 1e-6f)
            return false;
    }
    return true;
}

constexpr int kModelViewStackSize = 32;
constexpr int kProjectionStackSize = 8;
constexpr int kTextureStackSize = 4;

static Mat4f s_mvStack[kModelViewStackSize];
static int s_mvTop = 0;
static Mat4f s_projStack[kProjectionStackSize];
static int s_projTop = 0;
static Mat4f s_texStack[kTextureStackSize];
static int s_texTop = 0;

static RenderMatrixMode s_matrixMode = RenderMatrixMode::ModelView;
static bool s_projDirty = true;
static bool s_modelDirty = true;
static bool s_texMatDirty = true;
static bool s_texMatEnabled = false;

static inline Mat4f& activeMatrix()
{
    switch (s_matrixMode)
    {
        case RenderMatrixMode::Projection: return s_projStack[s_projTop];
        case RenderMatrixMode::Texture:    return s_texStack[s_texTop];
        case RenderMatrixMode::ModelView:  return s_mvStack[s_mvTop];
    }
    return s_mvStack[s_mvTop];
}

static inline void markActiveMatrixDirty()
{
    switch (s_matrixMode)
    {
        case RenderMatrixMode::Projection: s_projDirty = true; break;
        case RenderMatrixMode::Texture:    s_texMatDirty = true; break;
        case RenderMatrixMode::ModelView:  s_modelDirty = true; break;
    }
}

// ── Cached GU render state ──
static bool s_tex2DEnabled = false;
static bool s_cullEnabled = false;
static bool s_cullAll = false;
static int s_cullFace = static_cast<int>(RenderFace::Back);
static bool s_alphaTestEnabled = false;
static bool s_blendEnabled = false;
static bool s_depthTestEnabled = false;
static bool s_fogEnabled = false;
static bool s_lightingEnabled = false;
static bool s_depthMaskEnabled = true;
static int s_depthFunc = static_cast<int>(RenderCompare::LessEqual);
static int s_alphaFunc = static_cast<int>(RenderCompare::Greater);
static int s_alphaRef = 0x10;
static int s_blendSrc = -1;
static int s_blendDst = -1;
static unsigned int s_clearColor = 0xFF000000u;
static unsigned int s_clearDepth = 0u;
static unsigned int s_currentColor = 0xFFFFFFFFu;
static bool s_colorDirtyOnGu = true;
static unsigned int s_pixelMask = 0x00000000u;
static int s_shadeModel = GU_SMOOTH;
static int s_viewport[4] = {0, 0, kScreenW, kScreenH};

// Fog state
static RenderFogMode s_fogMode = RenderFogMode::Linear;
static float s_fogStart = 0.0f;
static float s_fogEnd = 64.0f;
static float s_fogDensity = 0.01f;
static unsigned int s_fogColor = 0x00000000u;
static bool s_fogDirty = true;

// Light state
static unsigned int s_lightAmbient[4] = {};
static unsigned int s_lightDiffuse[4] = {0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu};
static unsigned int s_lightSpecular[4] = {};
static unsigned int s_modelAmbient = 0xFFFFFFFFu;

static inline void resetMatrixStacks()
{
    s_mvTop = 0;
    s_projTop = 0;
    s_texTop = 0;
    s_mvStack[0] = matIdentity();
    s_projStack[0] = matIdentity();
    s_texStack[0] = matIdentity();
    s_projDirty = true;
    s_modelDirty = true;
    s_texMatDirty = true;
}

static void applyInitialGuState()
{
    sceGuDrawBuffer(GU_PSM_5650, reinterpret_cast<void*>(0), kBufW);
    sceGuDispBuffer(kScreenW, kScreenH, reinterpret_cast<void*>(kFbSize), kBufW);
    sceGuDepthBuffer(reinterpret_cast<void*>(kFbSize * 2), kBufW);
    sceGuOffset(2048 - kScreenW / 2, 2048 - kScreenH / 2);
    sceGuViewport(2048, 2048, kScreenW, kScreenH);
    sceGuScissor(0, 0, kScreenW, kScreenH);
    sceGuEnable(GU_SCISSOR_TEST);
    sceGuEnable(GU_CLIP_PLANES);
    sceGuEnable(GU_DITHER);
    sceGuDepthRange(65535, 0);
    sceGuClearDepth(0);
    sceGuDepthFunc(GU_GEQUAL);
    sceGuDepthMask(GU_FALSE);
    sceGuFrontFace(GU_CCW);
    sceGuShadeModel(GU_SMOOTH);
    sceGuTexFunc(GU_TFX_MODULATE, GU_TCC_RGBA);
    sceGuTexFilter(GU_NEAREST, GU_NEAREST);
    sceGuTexWrap(GU_REPEAT, GU_REPEAT);
    s_appliedMinFilter = GU_NEAREST;
    s_appliedMagFilter = GU_NEAREST;
    s_appliedWrapU = GU_REPEAT;
    s_appliedWrapV = GU_REPEAT;
    sceGuTexLevelMode(GU_TEXTURE_AUTO, -1.0f);
    sceGuTexScale(1.0f, 1.0f);
    sceGuTexOffset(0.0f, 0.0f);
    sceGuTexMapMode(GU_TEXTURE_COORDS, 0, 0);
    sceGuBlendFunc(GU_ADD, GU_SRC_ALPHA, GU_ONE_MINUS_SRC_ALPHA, 0, 0);
    sceGuAlphaFunc(GU_GREATER, 0x10, 0xFF);
    sceGuPixelMask(0x00000000u);
    sceGuColor(0xFFFFFFFFu);
    sceGuAmbient(0xFFFFFFFFu);
    sceGuAmbientColor(0xFFFFFFFFu);
    sceGuModelColor(0x00000000u, 0xFFFFFFFFu, 0xFFFFFFFFu, 0x00000000u);
    sceGuColorMaterial(GU_AMBIENT | GU_DIFFUSE);
    const Mat4f id = matIdentity();
    sceGuSetMatrix(GU_VIEW, reinterpret_cast<const ScePspFMatrix4*>(&id));
    sceGuSetMatrix(GU_PROJECTION, reinterpret_cast<const ScePspFMatrix4*>(&id));
    sceGuSetMatrix(GU_MODEL, reinterpret_cast<const ScePspFMatrix4*>(&id));
    sceGuSetMatrix(GU_TEXTURE, reinterpret_cast<const ScePspFMatrix4*>(&id));
}

static inline int guCompareDirect(RenderCompare fn);
static inline int guCompareReversedZ(RenderCompare fn);
static int mapBlendFactor(RenderBlendFactor f, unsigned int& fixVal);

static void reapplyCachedGuState()
{
    sceGuOffset(2048 - kScreenW / 2, 2048 - kScreenH / 2);
    const int x = s_viewport[0];
    const int y = s_viewport[1];
    const int w = s_viewport[2];
    const int h = s_viewport[3];
    const int topY = kScreenH - (y + h);
    sceGuViewport((2048 - kScreenW / 2) + x + w / 2, (2048 - kScreenH / 2) + topY + h / 2, w, h);
    if (s_customScissorActive)
    {
        sceGuScissor(s_customScissor[0], s_customScissor[1], s_customScissor[2], s_customScissor[3]);
    }
    else
    {
        int sx = std::max(0, x);
        int sy = std::max(0, topY);
        int ex = std::min(kScreenW, x + w);
        int ey = std::min(kScreenH, topY + h);
        if (ex < sx) ex = sx;
        if (ey < sy) ey = sy;
        sceGuScissor(sx, sy, ex - sx, ey - sy);
    }
    sceGuEnable(GU_SCISSOR_TEST);
    sceGuEnable(GU_CLIP_PLANES);
    sceGuEnable(GU_DITHER);
    sceGuDepthRange(65535, 0);
    sceGuClearColor(s_clearColor);
    sceGuClearDepth(s_clearDepth);
    sceGuDepthMask(s_depthMaskEnabled ? GU_FALSE : GU_TRUE);
    {
        const RenderCompare depthFn = (s_depthFunc >= 0) ? static_cast<RenderCompare>(s_depthFunc) : RenderCompare::LessEqual;
        sceGuDepthFunc(guCompareReversedZ(depthFn));
        const RenderCompare alphaFn = (s_alphaFunc >= 0) ? static_cast<RenderCompare>(s_alphaFunc) : RenderCompare::Greater;
        const int alphaRef = (s_alphaRef >= 0) ? s_alphaRef : 0x10;
        sceGuAlphaFunc(guCompareDirect(alphaFn), alphaRef, 0xFF);
        unsigned int srcFix = 0, dstFix = 0;
        const RenderBlendFactor bSrc = (s_blendSrc >= 0) ? static_cast<RenderBlendFactor>(s_blendSrc) : RenderBlendFactor::SrcAlpha;
        const RenderBlendFactor bDst = (s_blendDst >= 0) ? static_cast<RenderBlendFactor>(s_blendDst) : RenderBlendFactor::OneMinusSrcAlpha;
        const int guSrc = mapBlendFactor(bSrc, srcFix);
        const int guDst = mapBlendFactor(bDst, dstFix);
        sceGuBlendFunc(GU_ADD, guSrc, guDst, srcFix, dstFix);
    }
    sceGuPixelMask(s_pixelMask);
    sceGuShadeModel(s_shadeModel);
    sceGuTexFunc(GU_TFX_MODULATE, GU_TCC_RGBA);
    sceGuTexScale(1.0f, 1.0f);
    sceGuTexOffset(0.0f, 0.0f);
    sceGuColor(s_currentColor);
    sceGuAmbient(s_modelAmbient);
    sceGuAmbientColor(s_currentColor);
    sceGuModelColor(0x00000000u, 0xFFFFFFFFu, 0xFFFFFFFFu, 0x00000000u);
    sceGuColorMaterial(GU_AMBIENT | GU_DIFFUSE);
    sceGuFrontFace(s_cullFace == static_cast<int>(RenderFace::Front) ? GU_CW : GU_CCW);
    if (s_cullEnabled) sceGuEnable(GU_CULL_FACE); else sceGuDisable(GU_CULL_FACE);
    if (s_alphaTestEnabled) sceGuEnable(GU_ALPHA_TEST); else sceGuDisable(GU_ALPHA_TEST);
    if (s_blendEnabled) sceGuEnable(GU_BLEND); else sceGuDisable(GU_BLEND);
    if (s_depthTestEnabled) sceGuEnable(GU_DEPTH_TEST); else sceGuDisable(GU_DEPTH_TEST);
    if (s_fogEnabled) sceGuEnable(GU_FOG); else sceGuDisable(GU_FOG);
    if (s_lightingEnabled) sceGuEnable(GU_LIGHTING); else sceGuDisable(GU_LIGHTING);
    if (s_tex2DEnabled) sceGuEnable(GU_TEXTURE_2D); else sceGuDisable(GU_TEXTURE_2D);
    const Mat4f id = matIdentity();
    sceGuSetMatrix(GU_VIEW, reinterpret_cast<const ScePspFMatrix4*>(&id));
    s_appliedTexId = -1;
    s_appliedTex2D = s_tex2DEnabled;
    s_projDirty = true;
    s_modelDirty = true;
    s_texMatDirty = true;
    s_fogDirty = true;
    s_colorDirtyOnGu = true;
}

static void waitGeIdleAndDrain()
{
    // Interrupt-driven GE sync avoids 50us polling jitter before VBlank.
    sceGuSync(0, 0);
    drainDeferredFrees();
}

static void flushListAndRestart()
{
    if (!s_guInitialized)
        return;
    ++s_diagFlushes;
    if (s_listActive)
    {
        sceGuFinish();
        s_listActive = false;
        waitGeIdleAndDrain();
    }
    sceGuStart(GU_DIRECT, geListUncached());
    s_listActive = true;
    reapplyCachedGuState();
}

static inline void ensureListActive()
{
    if (!s_guInitialized)
        return;
    if (!s_listActive)
    {
        sceGuStart(GU_DIRECT, geListUncached());
        s_listActive = true;
        reapplyCachedGuState();
    }
}

static inline bool ensureListSpace(int neededBytes)
{
    ensureListActive();
    if (sceGuCheckList() + neededBytes + kGeListSafetyMargin >= kGeListBytes)
    {
        flushListAndRestart();
        return true;
    }
    return false;
}

static void* allocGeMemAligned16(int bytes)
{
    if (bytes <= 0)
        return nullptr;
    const int rounded = (bytes + 15) & ~15;
    ensureListSpace(rounded + 64);
    void* p = sceGuGetMemory(rounded + 16);
    if (!p)
        return nullptr;
    const std::uintptr_t aligned = (reinterpret_cast<std::uintptr_t>(p) + 15u) & ~static_cast<std::uintptr_t>(15u);
    return reinterpret_cast<void*>(aligned);
}

static inline int guCompareDirect(RenderCompare fn)
{
    switch (fn)
    {
        case RenderCompare::Never:        return GU_NEVER;
        case RenderCompare::Less:         return GU_LESS;
        case RenderCompare::Equal:        return GU_EQUAL;
        case RenderCompare::LessEqual:    return GU_LEQUAL;
        case RenderCompare::Greater:      return GU_GREATER;
        case RenderCompare::NotEqual:     return GU_NOTEQUAL;
        case RenderCompare::GreaterEqual: return GU_GEQUAL;
        case RenderCompare::Always:       return GU_ALWAYS;
    }
    return GU_ALWAYS;
}

static inline int guCompareReversedZ(RenderCompare fn)
{
    switch (fn)
    {
        case RenderCompare::Never:        return GU_NEVER;
        case RenderCompare::Less:         return GU_GREATER;
        case RenderCompare::Equal:        return GU_EQUAL;
        case RenderCompare::LessEqual:    return GU_GEQUAL;
        case RenderCompare::Greater:      return GU_LESS;
        case RenderCompare::NotEqual:     return GU_NOTEQUAL;
        case RenderCompare::GreaterEqual: return GU_LEQUAL;
        case RenderCompare::Always:       return GU_ALWAYS;
    }
    return GU_ALWAYS;
}

static int mapBlendFactor(RenderBlendFactor f, unsigned int& fixVal)
{
    switch (f)
    {
        case RenderBlendFactor::Zero:                fixVal = 0x00000000u; return GU_FIX;
        case RenderBlendFactor::One:                 fixVal = 0xFFFFFFFFu; return GU_FIX;
        case RenderBlendFactor::SrcColor:            return GU_SRC_COLOR;
        case RenderBlendFactor::OneMinusSrcColor:    return GU_ONE_MINUS_SRC_COLOR;
        case RenderBlendFactor::DstColor:            return GU_SRC_COLOR;
        case RenderBlendFactor::OneMinusDstColor:    return GU_ONE_MINUS_SRC_COLOR;
        case RenderBlendFactor::SrcAlpha:            return GU_SRC_ALPHA;
        case RenderBlendFactor::OneMinusSrcAlpha:    return GU_ONE_MINUS_SRC_ALPHA;
        case RenderBlendFactor::DstAlpha:            return GU_DST_ALPHA;
        case RenderBlendFactor::OneMinusDstAlpha:    return GU_ONE_MINUS_DST_ALPHA;
    }
    fixVal = 0xFFFFFFFFu;
    return GU_FIX;
}

static void applyFogIfNeeded()
{
    if (!s_fogDirty || !s_listActive)
        return;
    s_fogDirty = false;
    if (s_fogMode == RenderFogMode::Linear)
    {
        sceGuFog(s_fogStart, s_fogEnd, s_fogColor);
    }
    else
    {
        const float farDist = (s_fogDensity > 0.0001f) ? (2.5f / s_fogDensity) : 64.0f;
        sceGuFog(0.0f, farDist, s_fogColor);
    }
}

static void applyTextureIfNeeded(bool wantTexture)
{
    const bool enable = wantTexture && s_tex2DEnabled && s_boundTexId > 0 &&
                        static_cast<std::size_t>(s_boundTexId) < s_textures.size() &&
                        s_textures[s_boundTexId].valid;
    if (enable != s_appliedTex2D)
    {
        s_appliedTex2D = enable;
        if (enable) sceGuEnable(GU_TEXTURE_2D);
        else        sceGuDisable(GU_TEXTURE_2D);
    }
    if (!enable)
        return;
    if (s_appliedTexId != s_boundTexId)
    {
        s_appliedTexId = s_boundTexId;
        const PspTexture& t = s_textures[s_boundTexId];
        ++s_pspBindCount;
        sceGuTexMode(t.psm, t.mipCount, 0, t.swizzled ? 1 : 0);
        sceGuTexImage(0, t.potW, t.potH, t.tbw, t.data);
        for (int lv = 1; lv <= t.mipCount; ++lv)
            sceGuTexImage(lv, t.mipW[lv], t.mipH[lv], t.mipTbw[lv], t.mipData[lv]);
        const int wantMin = (t.mipCount > 0) ? GU_NEAREST_MIPMAP_NEAREST : t.minFilter;
        if (wantMin != s_appliedMinFilter || t.magFilter != s_appliedMagFilter)
        {
            s_appliedMinFilter = wantMin;
            s_appliedMagFilter = t.magFilter;
            sceGuTexFilter(wantMin, t.magFilter);
        }
        if (t.wrapU != s_appliedWrapU || t.wrapV != s_appliedWrapV)
        {
            s_appliedWrapU = t.wrapU;
            s_appliedWrapV = t.wrapV;
            sceGuTexWrap(t.wrapU, t.wrapV);
        }
        sceGuTexFlush();
    }
}

static bool s_modelIsScaled32 = false;

static void applyMatricesIfNeeded(bool compact16Scale)
{
    if (s_projDirty)
    {
        s_projDirty = false;
        sceGuSetMatrix(GU_PROJECTION, reinterpret_cast<const ScePspFMatrix4*>(&s_projStack[s_projTop]));
    }
    if (compact16Scale)
    {
        if (s_modelDirty || !s_modelIsScaled32)
        {
            const Mat4f& src = s_mvStack[s_mvTop];
            Mat4f mv;
            const float kScale32 = 32.0f;
            __asm__ volatile(
                "ulv.q  C000.q,  0(%1)\n"
                "ulv.q  C010.q, 16(%1)\n"
                "ulv.q  C020.q, 32(%1)\n"
                "ulv.q  C030.q, 48(%1)\n"
                "mtv    %2, S100\n"
                "vscl.q C000.q, C000.q, S100\n"
                "vscl.q C010.q, C010.q, S100\n"
                "vscl.q C020.q, C020.q, S100\n"
                "usv.q  C000.q,  0(%0)\n"
                "usv.q  C010.q, 16(%0)\n"
                "usv.q  C020.q, 32(%0)\n"
                "usv.q  C030.q, 48(%0)\n"
                :
                : "r"(mv.m), "r"(src.m), "r"(kScale32)
                : "memory"
            );
            sceGuSetMatrix(GU_MODEL, reinterpret_cast<const ScePspFMatrix4*>(&mv));
            s_modelDirty = false;
            s_modelIsScaled32 = true;
        }
    }
    else if (s_modelDirty || s_modelIsScaled32)
    {
        s_modelDirty = false;
        s_modelIsScaled32 = false;
        sceGuSetMatrix(GU_MODEL, reinterpret_cast<const ScePspFMatrix4*>(&s_mvStack[s_mvTop]));
    }
    if (s_texMatDirty)
    {
        s_texMatDirty = false;
        const Mat4f& tm = s_texStack[s_texTop];
        if (matIsIdentity(tm))
        {
            if (s_texMatEnabled)
            {
                s_texMatEnabled = false;
                sceGuTexMapMode(GU_TEXTURE_COORDS, 0, 0);
            }
        }
        else
        {
            sceGuSetMatrix(GU_TEXTURE, reinterpret_cast<const ScePspFMatrix4*>(&tm));
            if (!s_texMatEnabled)
            {
                s_texMatEnabled = true;
                sceGuTexMapMode(GU_TEXTURE_MATRIX, 0, 0);
            }
        }
    }
}

static int s_activeTexUnit = 0;
static bool s_lightmapEnabled = false;
static bool s_lightmapValid = false;
static float s_lightmapCoordU = 240.0f;
static float s_lightmapCoordV = 240.0f;
static std::uint32_t s_lightmap[256] = {};

static inline std::uint32_t pspApplyLightmapColor(std::uint32_t color, int sky, int block)
{
    const std::uint32_t light = s_lightmap[((sky & 15) << 4) | (block & 15)];
    const unsigned int r = color & 0xFFu;
    const unsigned int g = (color >> 8) & 0xFFu;
    const unsigned int b = (color >> 16) & 0xFFu;
    const unsigned int a = (color >> 24) & 0xFFu;
    const unsigned int lr = (light >> 16) & 0xFFu;
    const unsigned int lg = (light >> 8) & 0xFFu;
    const unsigned int lb = light & 0xFFu;
    const unsigned int outR = (r * lr + 127u) / 255u;
    const unsigned int outG = (g * lg + 127u) / 255u;
    const unsigned int outB = (b * lb + 127u) / 255u;
    return (a << 24) | (outB << 16) | (outG << 8) | outR;
}

static inline std::uint32_t pspApplyPackedBrightness(std::uint32_t color, int brightness)
{
    if (!s_lightmapValid)
        return color;
    const int sky = (brightness >> 20) & 15;
    const int block = (brightness >> 4) & 15;
    return pspApplyLightmapColor(color, sky, block);
}

static inline std::uint32_t pspApplyCurrentLightmap(std::uint32_t color)
{
    if (!s_lightmapEnabled || !s_lightmapValid)
        return color;
    int block = static_cast<int>(s_lightmapCoordU) >> 4;
    int sky = static_cast<int>(s_lightmapCoordV) >> 4;
    if (block < 0) block = 0; else if (block > 15) block = 15;
    if (sky < 0) sky = 0; else if (sky > 15) sky = 15;
    return pspApplyLightmapColor(color, sky, block);
}

static inline std::uint32_t pspEffectiveCurrentColor()
{
    return (s_lightmapEnabled && s_lightmapValid) ? pspApplyCurrentLightmap(s_currentColor) : s_currentColor;
}

static void applyColorIfNeeded(bool hasVertexColor)
{
    if (!hasVertexColor && s_colorDirtyOnGu)
    {
        const unsigned int effective = pspEffectiveCurrentColor();
        sceGuColor(effective);
        sceGuAmbientColor(effective);
        s_colorDirtyOnGu = false;
    }
}

static inline void applyDrawState(bool hasTexture, bool hasVertexColor, bool compact16Scale)
{
    applyTextureIfNeeded(hasTexture);
    if (s_fogEnabled)
        applyFogIfNeeded();
    applyMatricesIfNeeded(compact16Scale);
    applyColorIfNeeded(hasVertexColor);
}

// ── Static GE vertex buffers (mapped via mesh.pspVbo integer handle) ──
struct CompactTerrainVertex
{
    std::uint16_t u;
    std::uint16_t v;
    std::uint16_t color565;
    std::int16_t x;
    std::int16_t y;
    std::int16_t z;
};
static_assert(sizeof(CompactTerrainVertex) == 12, "CompactTerrainVertex must be 12 bytes");

struct PspStaticVbo
{
    void* data = nullptr;
    std::size_t byteSize = 0;
    int vertexCount = 0;
    int stride = 0;
    int vtype = 0;
    int guPrim = GU_TRIANGLES;
    bool compact16 = false;
    bool hasTexture = false;
    bool hasColor = false;
    bool hasNormals = false;
    bool inUse = false;
};

static std::vector<PspStaticVbo> s_staticVbos;

static unsigned int allocStaticVboSlot()
{
    if (s_staticVbos.empty())
        s_staticVbos.resize(1); // 0 is invalid
    for (std::size_t i = 1; i < s_staticVbos.size(); ++i)
    {
        if (!s_staticVbos[i].inUse)
        {
            s_staticVbos[i] = PspStaticVbo{};
            s_staticVbos[i].inUse = true;
            return static_cast<unsigned int>(i);
        }
    }
    const unsigned int id = static_cast<unsigned int>(s_staticVbos.size());
    PspStaticVbo slot;
    slot.inUse = true;
    s_staticVbos.push_back(slot);
    return id;
}

#if PLATFORM_MODEL_PERSISTENT_MESH
struct PspPersistentMeshSlot
{
    unsigned int vboId = 0;
    bool inUse = false;
};
static std::vector<PspPersistentMeshSlot> s_persistentMeshes;
#endif

static int primitiveToGu(RenderPrimitive prim, bool& expandQuads, bool& closeLoop)
{
    expandQuads = false;
    closeLoop = false;
    switch (prim)
    {
        case RenderPrimitive::Points:        return GU_POINTS;
        case RenderPrimitive::Lines:         return GU_LINES;
        case RenderPrimitive::LineLoop:      closeLoop = true; return GU_LINE_STRIP;
        case RenderPrimitive::LineStrip:     return GU_LINE_STRIP;
        case RenderPrimitive::Triangles:     return GU_TRIANGLES;
        case RenderPrimitive::TriangleStrip: return GU_TRIANGLE_STRIP;
        case RenderPrimitive::TriangleFan:   return GU_TRIANGLE_FAN;
        case RenderPrimitive::Quads:         expandQuads = true; return GU_TRIANGLES;
    }
    return GU_TRIANGLES;
}

static inline void readPosition(const unsigned char* v, bool posShort, int posOffset, float& x, float& y, float& z)
{
    if (posShort)
    {
        const std::int16_t* p = reinterpret_cast<const std::int16_t*>(v + posOffset);
        x = static_cast<float>(p[0]);
        y = static_cast<float>(p[1]);
        z = static_cast<float>(p[2]);
    }
    else
    {
        const float* p = reinterpret_cast<const float*>(v + posOffset);
        x = p[0];
        y = p[1];
        z = p[2];
    }
}

static inline void computeFloatGeLayout(bool hasTex, bool hasCol, bool hasNorm,
                                        int& vtype, int& outStride, int& offCol, int& offNorm, int& offPos)
{
    int off = 0;
    vtype = GU_VERTEX_32BITF | GU_TRANSFORM_3D;
    if (hasTex)
    {
        vtype |= GU_TEXTURE_32BITF;
        off += 8;
    }
    offCol = off;
    if (hasCol)
    {
        vtype |= GU_COLOR_8888;
        off += 4;
    }
    offNorm = off;
    if (hasNorm)
    {
        vtype |= GU_NORMAL_8BIT;
        off += 4; // 3 signed bytes + 1 pad byte (keeps float pos 4-byte aligned)
    }
    offPos = off;
    outStride = off + 12;
}

static inline void writeFloatGeVertex(unsigned char* dst, const unsigned char* src,
                                      bool posShort, int posOffset,
                                      bool hasTex, int texOffset,
                                      bool hasCol, int colOffset,
                                      bool hasNorm, int normOffset,
                                      int offCol, int offNorm, int offPos,
                                      bool hasBright = false, int brightOffset = 0,
                                      bool applyCurrentLm = false)
{
    if (hasTex)
    {
        std::memcpy(dst, src + texOffset, 8);
    }
    if (hasBright)
    {
        std::uint32_t col = s_currentColor;
        if (hasCol)
            std::memcpy(&col, src + colOffset, 4);
        int br = 0;
        std::memcpy(&br, src + brightOffset, 4);
        col = pspApplyPackedBrightness(col, br);
        std::memcpy(dst + offCol, &col, 4);
    }
    else if (hasCol)
    {
        std::uint32_t col = 0;
        std::memcpy(&col, src + colOffset, 4);
        if (applyCurrentLm)
            col = pspApplyCurrentLightmap(col);
        std::memcpy(dst + offCol, &col, 4);
    }
    if (hasNorm)
    {
        dst[offNorm + 0] = src[normOffset + 0];
        dst[offNorm + 1] = src[normOffset + 1];
        dst[offNorm + 2] = src[normOffset + 2];
        dst[offNorm + 3] = 0;
    }
    float x, y, z;
    readPosition(src, posShort, posOffset, x, y, z);
    float* p = reinterpret_cast<float*>(dst + offPos);
    p[0] = x;
    p[1] = y;
    p[2] = z;
}

// ── Emulated Display Lists (sky, water pass 1, models) ──
enum class PspDisplayCmdType : std::uint8_t
{
    DrawCaptured,
    PushMatrix,
    PopMatrix,
    Translate,
    Scale,
    Rotate,
    Color4f,
    BindTexture,
    CallList
};

struct PspDisplayCmd
{
    PspDisplayCmdType type;
    union
    {
        struct { float x, y, z; } translate;
        struct { float x, y, z; } scale;
        struct { float angle, x, y, z; } rotate;
        struct { float r, g, b, a; } color;
        int integer;
        std::uint32_t meshIndex;
    } data;
};

struct PspDisplayList
{
    std::vector<PspDisplayCmd> commands;
    std::vector<RenderCapturedMesh> meshes;
    bool inUse = false;
    int texCache = 0;
    bool texCacheValid = false;

    void clear()
    {
        for (auto& m : meshes)
            renderReleaseCapturedVbo(m);
        std::vector<PspDisplayCmd>().swap(commands);
        std::vector<RenderCapturedMesh>().swap(meshes);
        inUse = false;
        texCache = 0;
        texCacheValid = false;
    }
};

static std::vector<PspDisplayList> s_pspLists;
static int s_pspCurrentRecordingList = 0;

} // namespace

// ── Lifecycle & Profiling hooks (external linkage) ──
static std::size_t vramFreeBytes()
{
    std::size_t freeB = 0;
    for (const VramBlock& b : s_vramBlocks)
        if (!b.used) freeB += b.size;
    return freeB;
}

static unsigned int s_diagWindowStartUs = 0;
static unsigned int s_diagFrames = 0;
static unsigned int s_diagMinFrameUs = 0xFFFFFFFFu;
static unsigned int s_diagMaxFrameUs = 0u;
static unsigned int s_diagLastFrameUs = 0u;
static unsigned long long s_diagDrawsSum = 0;
static bool s_pspDiagFileEnabled = false;
static unsigned long long s_diagVertsSum = 0;
static bool s_diagHeaderWritten = false;

extern "C" void renderPspSetDiagFileEnabled(int enabled)
{
    s_pspDiagFileEnabled = (enabled != 0);
}

static void pspDiagTickFrame()
{
    if (!s_pspDiagFileEnabled)
        return;
    const unsigned int nowUs = sceKernelGetSystemTimeLow();
    if (!s_diagHeaderWritten)
    {
        s_diagHeaderWritten = true;
        s_diagWindowStartUs = nowUs;
        s_diagLastFrameUs = nowUs;
        FILE* f = std::fopen("psp_diag.txt", "w");
        if (f)
        {
            int meStage = 0, meErr = 0, meStatus = 0, meTableId = 0;
            uint32_t mePkt = 0, meProbeUs = 0;
            pspMeGetInitDiag(&meStage, &meErr, &mePkt, &meProbeUs, &meStatus, &meTableId);
            std::fprintf(f, "[BOOT] OptiCraft Portable Edition | slim=%d meAvail=%d meEdramMB=%u meStage=%d meErr=0x%08X pkt=0x%08X probeUs=%u meStat=%d meTbl=%d sysFreeKB=%u maxBlkKB=%u vramFreeKB=%u\n",
                PspBootstrap::isSlimRam() ? 1 : 0,
                pspMeIsAvailable(),
                static_cast<unsigned int>(pspMeEdramBytes() / (1024u * 1024u)),
                meStage, static_cast<unsigned int>(meErr), static_cast<unsigned int>(mePkt),
                static_cast<unsigned int>(meProbeUs), meStatus, meTableId,
                static_cast<unsigned int>(sceKernelTotalFreeMemSize() / 1024u),
                static_cast<unsigned int>(sceKernelMaxFreeMemSize() / 1024u),
                static_cast<unsigned int>(vramFreeBytes() / 1024u));
            std::fclose(f);
        }
        return;
    }

    const unsigned int dt = nowUs - s_diagLastFrameUs;
    s_diagLastFrameUs = nowUs;
    if (dt > 0u)
    {
        if (dt < s_diagMinFrameUs) s_diagMinFrameUs = dt;
        if (dt > s_diagMaxFrameUs) s_diagMaxFrameUs = dt;
    }
    ++s_diagFrames;
    s_diagDrawsSum += s_pspDrawCount;
    s_diagVertsSum += s_pspVertexCount;

    const unsigned int elapsedUs = nowUs - s_diagWindowStartUs;
    if (elapsedUs >= 5000000u && s_diagFrames > 0u)
    {
        PspMeStats ms{};
        pspMeGetAndResetStats(&ms);
        const float avgFps = (static_cast<float>(s_diagFrames) * 1000000.0f) / static_cast<float>(elapsedUs);
        const float minFps = (s_diagMaxFrameUs > 0u) ? (1000000.0f / static_cast<float>(s_diagMaxFrameUs)) : 0.0f;
        const unsigned int avgDraws = static_cast<unsigned int>(s_diagDrawsSum / s_diagFrames);
        const unsigned int avgVerts = static_cast<unsigned int>(s_diagVertsSum / s_diagFrames);

        FILE* f = std::fopen("psp_diag.txt", "a");
        if (f)
        {
            std::fprintf(f,
                "[5S] fps=%.1f min=%.1f draws=%u verts=%u flushes=%u | sysKB=%u maxKB=%u heapKB=%d vramKB=%u vboPoolKB=%u | "
                "ME(a=%u/%lluus p=%u/%lluus f=%u/%lluus) SC(a=%u/%lluus p=%u/%lluus) skip=%u wd=%u\n",
                avgFps, minFps, avgDraws, avgVerts, s_diagFlushes,
                static_cast<unsigned int>(sceKernelTotalFreeMemSize() / 1024u),
                static_cast<unsigned int>(sceKernelMaxFreeMemSize() / 1024u),
                PspBootstrap::freeHeapKb(),
                static_cast<unsigned int>(vramFreeBytes() / 1024u),
                static_cast<unsigned int>(s_vboPoolBytes / 1024u),
                ms.audioMeCalls, static_cast<unsigned long long>(ms.audioMeUs),
                ms.perlinMeCalls, static_cast<unsigned long long>(ms.perlinMeUs),
                ms.frustumMeCalls, static_cast<unsigned long long>(ms.frustumMeUs),
                ms.audioScCalls, static_cast<unsigned long long>(ms.audioScUs),
                ms.perlinScCalls, static_cast<unsigned long long>(ms.perlinScUs),
                ms.busySkips, ms.watchdogTrips);
            std::fclose(f);
        }

        s_diagWindowStartUs = nowUs;
        s_diagFrames = 0;
        s_diagMinFrameUs = 0xFFFFFFFFu;
        s_diagMaxFrameUs = 0u;
        s_diagDrawsSum = 0;
        s_diagVertsSum = 0;
        s_diagFlushes = 0;
    }
    s_pspDrawCount = 0;
    s_pspVertexCount = 0;
    s_pspBindCount = 0;
}

void pspGuInit()
{
    if (s_guInitialized)
        return;

    s_vboPool.reserve(kVboPoolMaxEntries);
    s_deferredFrees.reserve(128);
    vramInit();
    resetMatrixStacks();
    sceKernelDcacheWritebackInvalidateRange(s_geList, sizeof(s_geList));

    sceGuInit();
    sceGuStart(GU_DIRECT, geListUncached());
    applyInitialGuState();
    sceGuFinish();
    sceGuSync(0, 0);
    sceDisplayWaitVblankStart();
    sceGuDisplay(GU_TRUE);

    s_guInitialized = true;
    s_lastSwapVcount = sceDisplayGetVcount();

    sceGuStart(GU_DIRECT, geListUncached());
    s_listActive = true;
    reapplyCachedGuState();
}

static void (*s_vblankSlackCb)(int budgetUs) = nullptr;

extern "C" void renderPspSetVBlankSlackCallback(void (*cb)(int budgetUs))
{
    s_vblankSlackCb = cb;
}

static unsigned int s_lastSwapTimeUs = 0;

void pspGuSwapBuffers()
{
    if (!s_guInitialized)
        return;

    if (s_listActive)
    {
        sceGuFinish();
        s_listActive = false;
        // Run optional CPU-only mesh work AFTER sceGuFinish() while the GE drains
        // the submitted frame, leaving a 3 ms (3000 us) safety margin before VBlank
        // so we never delay list submission or miss a VBlank.
        if (s_vblankSlackCb != nullptr)
        {
            const unsigned int targetPeriodUs = s_lock30Fps ? 33333u : 16667u;
            const unsigned int elapsedUs = sceKernelGetSystemTimeLow() - s_lastSwapTimeUs;
            constexpr unsigned int kVBlankGuardUs = 3000u;
            if (elapsedUs + kVBlankGuardUs < targetPeriodUs)
            {
                const int slackUs = static_cast<int>(targetPeriodUs - elapsedUs - kVBlankGuardUs);
                if (slackUs >= 250)
                    s_vblankSlackCb(slackUs);
            }
        }
        waitGeIdleAndDrain();
    }

    // Exact kernel VBlank sync eliminates mid-scanout flicker on real PSP hardware.
    sceDisplayWaitVblankStart();
    if (s_lock30Fps && static_cast<unsigned int>(sceDisplayGetVcount() - s_lastSwapVcount) < 2u)
        sceDisplayWaitVblankStart();
    sceGuSwapBuffers();
    s_lastSwapVcount = sceDisplayGetVcount();
    s_lastSwapTimeUs = sceKernelGetSystemTimeLow();
    pspDiagTickFrame();

    // Rotate to alternate GE list before starting the next frame so the CPU never
    // writes into the command list buffer that just finished submitting.
    s_geListIdx ^= 1;
    sceGuStart(GU_DIRECT, geListUncached());
    s_listActive = true;
    reapplyCachedGuState();
}

void pspGuShutdown()
{
    if (!s_guInitialized)
        return;

    if (s_listActive)
    {
        sceGuFinish();
        s_listActive = false;
    }
    waitGeIdleAndDrain();

    for (auto& dl : s_pspLists)
        dl.clear();
    s_pspLists.clear();

    for (std::size_t i = 1; i < s_staticVbos.size(); ++i)
    {
        if (s_staticVbos[i].data)
        {
            std::free(s_staticVbos[i].data);
            s_staticVbos[i].data = nullptr;
        }
        s_staticVbos[i].inUse = false;
    }
    s_staticVbos.clear();

    for (std::size_t i = 1; i < s_textures.size(); ++i)
    {
        if (s_textures[i].data)
        {
            if (s_textures[i].inVram) vramFree(s_textures[i].data);
            else                      std::free(s_textures[i].data);
            s_textures[i].data = nullptr;
        }
        s_textures[i].inUse = false;
        s_textures[i].valid = false;
    }
    s_textures.clear();
    drainDeferredFrees();
    vboPoolPurge();

    sceGuDisplay(GU_FALSE);
    sceGuTerm();
    s_guInitialized = false;
}

void pspRenderGetStats(unsigned int& draws, unsigned int& verts, unsigned int& binds)
{
    draws = s_pspDrawCount;
    verts = s_pspVertexCount;
    binds = s_pspBindCount;
}

void pspRenderResetStats()
{
    s_pspDrawCount = 0;
    s_pspVertexCount = 0;
    s_pspBindCount = 0;
}

// ── RenderAPI implementation ──
void renderEnable(RenderCapability capability)
{
    if (!s_guInitialized)
        return;
    ensureListActive();
    switch (capability)
    {
        case RenderCapability::Texture2D:
            if (s_activeTexUnit == 1)
            {
                if (!s_lightmapEnabled)
                {
                    s_lightmapEnabled = true;
                    s_colorDirtyOnGu = true;
                }
            }
            else
            {
                s_tex2DEnabled = true;
            }
            break;
        case RenderCapability::ColorMaterial:
            sceGuColorMaterial(GU_AMBIENT | GU_DIFFUSE);
            break;
        case RenderCapability::CullFace:
            if (!s_cullEnabled) { s_cullEnabled = true; sceGuEnable(GU_CULL_FACE); }
            break;
        case RenderCapability::AlphaTest:
            if (!s_alphaTestEnabled) { s_alphaTestEnabled = true; sceGuEnable(GU_ALPHA_TEST); }
            break;
        case RenderCapability::Blend:
            if (!s_blendEnabled) { s_blendEnabled = true; sceGuEnable(GU_BLEND); }
            break;
        case RenderCapability::DepthTest:
            if (!s_depthTestEnabled) { s_depthTestEnabled = true; sceGuEnable(GU_DEPTH_TEST); }
            break;
        case RenderCapability::Fog:
            if (!s_fogEnabled) { s_fogEnabled = true; sceGuEnable(GU_FOG); }
            s_fogDirty = true;
            break;
        case RenderCapability::Lighting:
            if (!s_lightingEnabled) { s_lightingEnabled = true; sceGuEnable(GU_LIGHTING); }
            break;
        case RenderCapability::Light0:
            sceGuEnable(GU_LIGHT0);
            break;
        case RenderCapability::Light1:
            sceGuEnable(GU_LIGHT1);
            break;
        case RenderCapability::Normalize:
        case RenderCapability::RescaleNormal:
        case RenderCapability::PolygonOffsetFill:
            break;
    }
}

void renderDisable(RenderCapability capability)
{
    if (!s_guInitialized)
        return;
    ensureListActive();
    switch (capability)
    {
        case RenderCapability::Texture2D:
            if (s_activeTexUnit == 1)
            {
                if (s_lightmapEnabled)
                {
                    s_lightmapEnabled = false;
                    s_colorDirtyOnGu = true;
                }
            }
            else
            {
                s_tex2DEnabled = false;
            }
            break;
        case RenderCapability::ColorMaterial:
            break;
        case RenderCapability::CullFace:
            if (s_cullEnabled) { s_cullEnabled = false; sceGuDisable(GU_CULL_FACE); }
            break;
        case RenderCapability::AlphaTest:
            if (s_alphaTestEnabled) { s_alphaTestEnabled = false; sceGuDisable(GU_ALPHA_TEST); }
            break;
        case RenderCapability::Blend:
            if (s_blendEnabled) { s_blendEnabled = false; sceGuDisable(GU_BLEND); }
            break;
        case RenderCapability::DepthTest:
            if (s_depthTestEnabled) { s_depthTestEnabled = false; sceGuDisable(GU_DEPTH_TEST); }
            break;
        case RenderCapability::Fog:
            if (s_fogEnabled) { s_fogEnabled = false; sceGuDisable(GU_FOG); }
            break;
        case RenderCapability::Lighting:
            if (s_lightingEnabled) { s_lightingEnabled = false; sceGuDisable(GU_LIGHTING); }
            break;
        case RenderCapability::Light0:
            sceGuDisable(GU_LIGHT0);
            break;
        case RenderCapability::Light1:
            sceGuDisable(GU_LIGHT1);
            break;
        case RenderCapability::Normalize:
        case RenderCapability::RescaleNormal:
        case RenderCapability::PolygonOffsetFill:
            break;
    }
}

void renderBlendFunc(RenderBlendFactor source, RenderBlendFactor destination)
{
    const int s = static_cast<int>(source);
    const int d = static_cast<int>(destination);
    if (s_blendSrc == s && s_blendDst == d)
        return;
    s_blendSrc = s;
    s_blendDst = d;
    if (!s_guInitialized)
        return;
    ensureListActive();
    unsigned int srcFix = 0, dstFix = 0;
    const int guSrc = mapBlendFactor(source, srcFix);
    const int guDst = mapBlendFactor(destination, dstFix);
    sceGuBlendFunc(GU_ADD, guSrc, guDst, srcFix, dstFix);
}

void renderDepthMask(bool enabled)
{
    if (s_depthMaskEnabled == enabled)
        return;
    s_depthMaskEnabled = enabled;
    if (!s_guInitialized)
        return;
    ensureListActive();
    // Inverted on PSP GU: GU_TRUE disables depth writes.
    sceGuDepthMask(enabled ? GU_FALSE : GU_TRUE);
}

void renderDepthFunc(RenderCompare function)
{
    const int fn = static_cast<int>(function);
    if (s_depthFunc == fn)
        return;
    s_depthFunc = fn;
    if (!s_guInitialized)
        return;
    ensureListActive();
    sceGuDepthFunc(guCompareReversedZ(function));
}

void renderAlphaFunc(RenderCompare function, float reference)
{
    const int fn = static_cast<int>(function);
    int ref = static_cast<int>(reference * 255.0f + 0.5f);
    if (ref < 0) ref = 0;
    if (ref > 255) ref = 255;
    if (s_alphaFunc == fn && s_alphaRef == ref)
        return;
    s_alphaFunc = fn;
    s_alphaRef = ref;
    if (!s_guInitialized)
        return;
    ensureListActive();
    sceGuAlphaFunc(guCompareDirect(function), ref, 0xFF);
}

void renderCullFace(RenderFace face)
{
    const int f = static_cast<int>(face);
    if (s_cullFace == f)
        return;
    s_cullFace = f;
    s_cullAll = (face == RenderFace::FrontAndBack);
    if (!s_guInitialized)
        return;
    ensureListActive();
    if (face == RenderFace::Front)
        sceGuFrontFace(GU_CW);
    else if (face == RenderFace::Back)
        sceGuFrontFace(GU_CCW);
}

void renderColorMask(bool red, bool green, bool blue, bool alpha)
{
    // Bit = 1 disables channel write on PSP GU.
    const unsigned int mask =
        (red   ? 0u : 0x000000FFu) |
        (green ? 0u : 0x0000FF00u) |
        (blue  ? 0u : 0x00FF0000u) |
        (alpha ? 0u : 0xFF000000u);
    if (s_pixelMask == mask)
        return;
    s_pixelMask = mask;
    if (!s_guInitialized)
        return;
    ensureListActive();
    sceGuPixelMask(mask);
}

void renderBindTexture(int texture)
{
    if (s_pspCurrentRecordingList > 0)
    {
        PspDisplayCmd cmd;
        cmd.type = PspDisplayCmdType::BindTexture;
        cmd.data.integer = texture;
        s_pspLists[s_pspCurrentRecordingList].commands.push_back(cmd);
        return;
    }
    if (texture < 0)
        texture = 0;
    s_boundTexId = texture;
}

void renderSetActiveTextureUnit(int textureUnit)
{
    s_activeTexUnit = (textureUnit == 0x84C1) ? 1 : 0;
}
void renderSetClientActiveTextureUnit(int) {}
void renderSetMultiTextureCoord(int textureUnit, float u, float v)
{
    if (textureUnit == 0x84C1)
    {
        s_lightmapCoordU = u;
        s_lightmapCoordV = v;
        if (s_lightmapEnabled)
            s_colorDirtyOnGu = true;
    }
}
static bool s_legacyGammaEnabled = false;
static unsigned char s_legacyLut[256];
static unsigned char s_legacyFwd4[16];
static unsigned char s_legacyInv4[16];
static unsigned char s_legacyFwd5[32];
static unsigned char s_legacyInv5[32];
static unsigned char s_legacyFwd6[64];
static unsigned char s_legacyInv6[64];
static bool s_legacyLutBuilt = false;

static void ensureLegacyLut()
{
    if (s_legacyLutBuilt)
        return;
    auto buildLut = [](unsigned char* dst, int maxVal, float exponent) {
        for (int i = 0; i <= maxVal; ++i)
        {
            const float v = std::pow(static_cast<float>(i) / static_cast<float>(maxVal), exponent) * static_cast<float>(maxVal);
            int iv = static_cast<int>(v + 0.5f);
            if (iv < 0) iv = 0;
            if (iv > maxVal) iv = maxVal;
            dst[i] = static_cast<unsigned char>(iv);
        }
    };
    buildLut(s_legacyLut, 255, 1.0f / 1.7f);
    buildLut(s_legacyFwd4, 15, 1.0f / 1.7f);
    buildLut(s_legacyInv4, 15, 1.7f);
    buildLut(s_legacyFwd5, 31, 1.0f / 1.7f);
    buildLut(s_legacyInv5, 31, 1.7f);
    buildLut(s_legacyFwd6, 63, 1.0f / 1.7f);
    buildLut(s_legacyInv6, 63, 1.7f);
    s_legacyLutBuilt = true;
}

static inline unsigned short packTexel16World(int psm, const unsigned char* p)
{
    if (s_legacyGammaEnabled && s_legacyLutBuilt)
    {
        unsigned char graded[4] = { s_legacyLut[p[0]], s_legacyLut[p[1]], s_legacyLut[p[2]], p[3] };
        return packTexel16(psm, graded);
    }
    return packTexel16(psm, p);
}

static void pspDownsample2x2AlphaWeighted(const unsigned char* src, int srcW, int srcH, unsigned char* dst)
{
    const int dstW = srcW >> 1;
    const int dstH = srcH >> 1;
    for (int y = 0; y < dstH; ++y)
    {
        const int sy0 = y << 1;
        const int sy1 = sy0 + 1;
        for (int x = 0; x < dstW; ++x)
        {
            const int sx0 = x << 1;
            const int sx1 = sx0 + 1;
            const unsigned char* p00 = src + (static_cast<std::size_t>(sy0) * srcW + sx0) * 4u;
            const unsigned char* p10 = src + (static_cast<std::size_t>(sy0) * srcW + sx1) * 4u;
            const unsigned char* p01 = src + (static_cast<std::size_t>(sy1) * srcW + sx0) * 4u;
            const unsigned char* p11 = src + (static_cast<std::size_t>(sy1) * srcW + sx1) * 4u;
            const unsigned int aSum = static_cast<unsigned int>(p00[3]) + p10[3] + p01[3] + p11[3];
            unsigned char* out = dst + (static_cast<std::size_t>(y) * dstW + x) * 4u;
            if (aSum == 0u)
            {
                out[0] = out[1] = out[2] = out[3] = 0;
            }
            else
            {
                const unsigned int rSum = p00[0] * p00[3] + p10[0] * p10[3] + p01[0] * p01[3] + p11[0] * p11[3];
                const unsigned int gSum = p00[1] * p00[3] + p10[1] * p10[3] + p01[1] * p01[3] + p11[1] * p11[3];
                const unsigned int bSum = p00[2] * p00[3] + p10[2] * p10[3] + p01[2] * p01[3] + p11[2] * p11[3];
                out[0] = static_cast<unsigned char>((rSum + (aSum >> 1)) / aSum);
                out[1] = static_cast<unsigned char>((gSum + (aSum >> 1)) / aSum);
                out[2] = static_cast<unsigned char>((bSum + (aSum >> 1)) / aSum);
                out[3] = static_cast<unsigned char>((aSum + 2u) >> 2);
            }
        }
    }
}

static void regradeAllPspTextures(bool enabled)
{
    ensureLegacyLut();
    const unsigned char* lut4 = enabled ? s_legacyFwd4 : s_legacyInv4;
    const unsigned char* lut5 = enabled ? s_legacyFwd5 : s_legacyInv5;
    const unsigned char* lut6 = enabled ? s_legacyFwd6 : s_legacyInv6;

    for (std::size_t i = 1; i < s_textures.size(); ++i)
    {
        PspTexture& t = s_textures[i];
        if (!t.inUse || !t.valid || !t.data || t.byteSize < 2 || t.legacyGraded == enabled)
            continue;
        unsigned short* px = static_cast<unsigned short*>(t.inVram ? uncachedPtr(t.data) : t.data);
        const std::size_t count = t.byteSize >> 1;
        if (t.psm == GU_PSM_8888)
        {
            t.legacyGraded = enabled;
            continue;
        }
        if (t.psm == GU_PSM_5650)
        {
            for (std::size_t k = 0; k < count; ++k)
            {
                const unsigned short c = px[k];
                px[k] = static_cast<unsigned short>(
                    lut5[c & 31u] |
                    (static_cast<unsigned short>(lut6[(c >> 5) & 63u]) << 5) |
                    (static_cast<unsigned short>(lut5[(c >> 11) & 31u]) << 11));
            }
        }
        else if (t.psm == GU_PSM_5551)
        {
            for (std::size_t k = 0; k < count; ++k)
            {
                const unsigned short c = px[k];
                px[k] = static_cast<unsigned short>(
                    lut5[c & 31u] |
                    (static_cast<unsigned short>(lut5[(c >> 5) & 31u]) << 5) |
                    (static_cast<unsigned short>(lut5[(c >> 10) & 31u]) << 10) |
                    (c & 0x8000u));
            }
        }
        else
        {
            for (std::size_t k = 0; k < count; ++k)
            {
                const unsigned short c = px[k];
                px[k] = static_cast<unsigned short>(
                    lut4[c & 15u] |
                    (static_cast<unsigned short>(lut4[(c >> 4) & 15u]) << 4) |
                    (static_cast<unsigned short>(lut4[(c >> 8) & 15u]) << 8) |
                    (c & 0xF000u));
            }
        }
        t.legacyGraded = enabled;
        if (!t.inVram)
            sceKernelDcacheWritebackRange(t.data, static_cast<unsigned int>(t.byteSize));
    }
    s_appliedTexId = -1;
}

void renderSetLightmapColors(const std::uint32_t* colors, int count)
{
    if (!colors || count <= 0)
    {
        s_lightmapValid = false;
        return;
    }
    const int n = std::min(count, 256);
    std::memcpy(s_lightmap, colors, static_cast<std::size_t>(n) * sizeof(std::uint32_t));
    s_lightmapValid = (count >= 256);
    if (s_lightmapEnabled)
        s_colorDirtyOnGu = true;
}

void renderColor4f(float r, float g, float b, float a)
{
    if (s_pspCurrentRecordingList > 0)
    {
        PspDisplayCmd cmd;
        cmd.type = PspDisplayCmdType::Color4f;
        cmd.data.color = {r, g, b, a};
        s_pspLists[s_pspCurrentRecordingList].commands.push_back(cmd);
        return;
    }
    const unsigned int c = packAbgr(r, g, b, a);
    if (s_currentColor == c && !s_colorDirtyOnGu)
        return;
    s_currentColor = c;
    if (!s_guInitialized)
    {
        s_colorDirtyOnGu = true;
        return;
    }
    ensureListActive();
    const unsigned int effective = pspEffectiveCurrentColor();
    sceGuColor(effective);
    sceGuAmbientColor(effective);
    s_colorDirtyOnGu = false;
}

void renderColor3f(float r, float g, float b)
{
    renderColor4f(r, g, b, 1.0f);
}

void renderNormal3f(float, float, float) {}

void renderGenerateTextures(int count, int* textures)
{
    if (count <= 0 || textures == nullptr)
        return;
    if (s_textures.empty())
        s_textures.resize(1); // 0 is reserved (unbound)

    for (int i = 0; i < count; ++i)
    {
        int found = 0;
        for (std::size_t slot = 1; slot < s_textures.size(); ++slot)
        {
            if (!s_textures[slot].inUse)
            {
                found = static_cast<int>(slot);
                break;
            }
        }
        if (found == 0)
        {
            found = static_cast<int>(s_textures.size());
            s_textures.push_back(PspTexture{});
        }
        s_textures[found] = PspTexture{};
        s_textures[found].inUse = true;
        textures[i] = found;
    }
}

void renderDeleteTextures(int count, const int* textures)
{
    if (count <= 0 || textures == nullptr)
        return;
    for (int i = 0; i < count; ++i)
    {
        const int id = textures[i];
        if (id <= 0 || static_cast<std::size_t>(id) >= s_textures.size())
            continue;
        PspTexture& t = s_textures[id];
        if (t.data)
            scheduleFree(t.data, t.inVram);
        t = PspTexture{};
        if (s_boundTexId == id)
            s_boundTexId = 0;
        if (s_appliedTexId == id)
            s_appliedTexId = -1;
    }
}

void renderTextureImageRgba(int level, int width, int height, const void* pixels)
{
    if (level > 0)
        return;
    if (s_boundTexId <= 0 || static_cast<std::size_t>(s_boundTexId) >= s_textures.size())
        return;
    if (width <= 0 || height <= 0)
        return;

    PspTexture& t = s_textures[s_boundTexId];
    const unsigned char* srcScan = static_cast<const unsigned char*>(pixels);
    int psm = GU_PSM_4444;
    if (srcScan)
    {
        bool hasAlpha = false;
        bool hasPartialAlpha = false;
        const int pixelCount = width * height;
        for (int i = 0; i < pixelCount; ++i)
        {
            const unsigned char a = srcScan[static_cast<std::size_t>(i) * 4u + 3u];
            if (a != 255u)
            {
                hasAlpha = true;
                if (a != 0u)
                {
                    hasPartialAlpha = true;
                    break;
                }
            }
        }
        if (!hasAlpha) psm = GU_PSM_5650;
        else if (!hasPartialAlpha) psm = GU_PSM_5551;
        else if (width <= 64 && height <= 64) psm = GU_PSM_8888;
        else psm = GU_PSM_4444;
    }
    const int potW = static_cast<int>(pspNextPot(static_cast<unsigned int>(width)));
    const int potH = static_cast<int>(pspNextPot(static_cast<unsigned int>(height)));
    const int tbw = (potW < 8) ? 8 : potW;
    const std::size_t bytesPerTexel = (psm == GU_PSM_8888) ? 4u : 2u;
    std::size_t byteSize = static_cast<std::size_t>(tbw) * static_cast<std::size_t>(potH) * bytesPerTexel;
    const bool swizzled = (psm != GU_PSM_8888) && (tbw >= 8 && potH >= 8);

    // Replace existing allocation if dimensions/storage changed
    if (t.data)
    {
        if (t.byteSize != byteSize)
        {
            scheduleFree(t.data, t.inVram);
            t.data = nullptr;
            t.inVram = false;
        }
    }

    // Generate 3 hardware mip levels for 256x256 square atlases (terrain.png)
    const int mipCount = (pixels != nullptr && potW == 256 && potH == 256 && width == 256 && height == 256 && swizzled) ? 3 : 0;
    std::size_t mipOffsets[PspTexture::kMaxMipLevels] = { 0, 0, 0, 0 };
    int mipW[PspTexture::kMaxMipLevels] = { potW, 0, 0, 0 };
    int mipH[PspTexture::kMaxMipLevels] = { potH, 0, 0, 0 };
    int mipTbw[PspTexture::kMaxMipLevels] = { tbw, 0, 0, 0 };
    std::size_t totalByteSize = byteSize;
    if (mipCount > 0)
    {
        for (int lv = 1; lv <= mipCount; ++lv)
        {
            totalByteSize = (totalByteSize + 15u) & ~static_cast<std::size_t>(15u);
            mipOffsets[lv] = totalByteSize;
            mipW[lv] = potW >> lv;
            mipH[lv] = potH >> lv;
            mipTbw[lv] = (mipW[lv] < 8) ? 8 : mipW[lv];
            totalByteSize += static_cast<std::size_t>(mipTbw[lv]) * static_cast<std::size_t>(mipH[lv]) * 2u;
        }
    }
    if (t.data && t.byteSize != totalByteSize)
    {
        scheduleFree(t.data, t.inVram);
        t.data = nullptr;
        t.inVram = false;
    }
    byteSize = totalByteSize;

    if (!t.data)
    {
        // Keep large UI sheets (> 192 KB) in Main RAM so world atlases (including
        // mipmapped 256x256 terrain.png ~170 KB) stay in fast EDRAM VRAM.
        void* p = (byteSize <= 192u * 1024u) ? vramAlloc(byteSize) : nullptr;
        if (p)
        {
            t.data = p;
            t.inVram = true;
        }
        else
        {
            p = memalign(16, byteSize);
            if (!p)
                return;
            t.data = p;
            t.inVram = false;
        }
    }

    t.byteSize = byteSize;
    t.srcW = width;
    t.srcH = height;
    t.potW = potW;
    t.potH = potH;
    t.tbw = tbw;
    t.psm = psm;
    t.swizzled = swizzled;
    t.mipCount = mipCount;
    for (int lv = 0; lv < PspTexture::kMaxMipLevels; ++lv)
    {
        if (lv <= mipCount)
        {
            t.mipData[lv] = static_cast<unsigned char*>(t.data) + mipOffsets[lv];
            t.mipW[lv] = mipW[lv];
            t.mipH[lv] = mipH[lv];
            t.mipTbw[lv] = mipTbw[lv];
        }
        else
        {
            t.mipData[lv] = nullptr;
            t.mipW[lv] = t.mipH[lv] = t.mipTbw[lv] = 0;
        }
    }
    t.valid = true;
    t.legacyGraded = s_legacyGammaEnabled;

    unsigned char* dst = static_cast<unsigned char*>(t.inVram ? uncachedPtr(t.data) : t.data);
    const unsigned char* src = static_cast<const unsigned char*>(pixels);

    if (!src)
    {
        std::memset(dst, 0, byteSize);
    }
    else if (psm == GU_PSM_8888)
    {
        unsigned int* dst32 = reinterpret_cast<unsigned int*>(dst);
        for (int y = 0; y < potH; ++y)
        {
            const int sy = (potH == height) ? y : std::min(height - 1, (y * height) / potH);
            const unsigned char* srcRow = src + static_cast<std::size_t>(sy) * width * 4u;
            for (int x = 0; x < potW; ++x)
            {
                const int sx = (potW == width) ? x : std::min(width - 1, (x * width) / potW);
                const unsigned char* p = srcRow + static_cast<std::size_t>(sx) * 4u;
                dst32[static_cast<std::size_t>(y) * static_cast<std::size_t>(tbw) + static_cast<std::size_t>(x)] =
                    static_cast<unsigned int>(p[0]) |
                    (static_cast<unsigned int>(p[1]) << 8) |
                    (static_cast<unsigned int>(p[2]) << 16) |
                    (static_cast<unsigned int>(p[3]) << 24);
            }
        }
    }
    else if (potW == width && potH == height)
    {
        for (int y = 0; y < potH; ++y)
        {
            const unsigned char* srcRow = src + static_cast<std::size_t>(y) * width * 4u;
            for (int x = 0; x < potW; ++x)
                writeTexel16(dst, x, y, tbw, swizzled, packTexel16World(psm, srcRow + static_cast<std::size_t>(x) * 4u));
        }
        if (mipCount > 0)
        {
            std::vector<unsigned char> prevBuf, curBuf;
            const unsigned char* prevPtr = src;
            int prevW = potW, prevH = potH;
            for (int lv = 1; lv <= mipCount; ++lv)
            {
                const int curW = mipW[lv], curH = mipH[lv];
                curBuf.resize(static_cast<std::size_t>(curW) * static_cast<std::size_t>(curH) * 4u);
                pspDownsample2x2AlphaWeighted(prevPtr, prevW, prevH, curBuf.data());
                unsigned char* mipDst = dst + mipOffsets[lv];
                for (int y = 0; y < curH; ++y)
                {
                    const unsigned char* row = curBuf.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(curW) * 4u;
                    for (int x = 0; x < curW; ++x)
                        writeTexel16(mipDst, x, y, mipTbw[lv], swizzled, packTexel16World(psm, row + static_cast<std::size_t>(x) * 4u));
                }
                prevBuf.swap(curBuf);
                prevPtr = prevBuf.data();
                prevW = curW;
                prevH = curH;
            }
        }
    }
    else
    {
        for (int y = 0; y < potH; ++y)
        {
            int sy = (y * height) / potH;
            if (sy >= height) sy = height - 1;
            const unsigned char* srcRow = src + static_cast<std::size_t>(sy) * width * 4u;
            for (int x = 0; x < potW; ++x)
            {
                int sx = (x * width) / potW;
                if (sx >= width) sx = width - 1;
                writeTexel16(dst, x, y, tbw, swizzled, packTexel16World(psm, srcRow + static_cast<std::size_t>(sx) * 4u));
            }
        }
    }

    if (!t.inVram)
        sceKernelDcacheWritebackRange(t.data, static_cast<unsigned int>(byteSize));

    if (s_appliedTexId == s_boundTexId)
        s_appliedTexId = -1;
}

void renderTextureSubImageRgba(int level, int x, int y, int width, int height, const void* pixels)
{
    if (level > 0 || pixels == nullptr || width <= 0 || height <= 0)
        return;
    if (s_boundTexId <= 0 || static_cast<std::size_t>(s_boundTexId) >= s_textures.size())
        return;
    PspTexture& t = s_textures[s_boundTexId];
    if (!t.valid || !t.data)
        return;

    unsigned char* dst = static_cast<unsigned char*>(t.inVram ? uncachedPtr(t.data) : t.data);
    const unsigned char* src = static_cast<const unsigned char*>(pixels);

    if (t.srcW > 0 && t.srcH > 0 && (t.srcW != t.potW || t.srcH != t.potH))
    {
        const int nx = (x * t.potW) / t.srcW;
        const int ny = (y * t.potH) / t.srcH;
        int nw = ((x + width) * t.potW + t.srcW - 1) / t.srcW - nx;
        int nh = ((y + height) * t.potH + t.srcH - 1) / t.srcH - ny;
        if (nw < 1) nw = 1;
        if (nh < 1) nh = 1;
        for (int ry = 0; ry < nh; ++ry)
        {
            const int dy = ny + ry;
            if (dy < 0 || dy >= t.potH) continue;
            const int sy = (ry * height) / nh;
            for (int rx = 0; rx < nw; ++rx)
            {
                const int dx = nx + rx;
                if (dx < 0 || dx >= t.potW) continue;
                const int sx = (rx * width) / nw;
                const unsigned char* p = src + (static_cast<std::size_t>(sy) * width + sx) * 4u;
                writeTexel16(dst, dx, dy, t.tbw, t.swizzled, packTexel16World(t.psm, p));
            }
        }
    }
    else
    {
        for (int ry = 0; ry < height; ++ry)
        {
            const int dy = y + ry;
            if (dy < 0 || dy >= t.potH) continue;
            const unsigned char* srcRow = src + static_cast<std::size_t>(ry) * width * 4u;
            for (int rx = 0; rx < width; ++rx)
            {
                const int dx = x + rx;
                if (dx < 0 || dx >= t.potW) continue;
                writeTexel16(dst, dx, dy, t.tbw, t.swizzled, packTexel16(t.psm, srcRow + static_cast<std::size_t>(rx) * 4u));
            }
        }
    }

    if (!t.inVram)
        sceKernelDcacheWritebackRange(t.data, static_cast<unsigned int>(t.byteSize));
    if (s_listActive)
        sceGuTexFlush();
    if (s_appliedTexId == s_boundTexId)
        s_appliedTexId = -1;
}

void renderTextureParameters(bool blur, bool, bool clamp)
{
    if (s_boundTexId <= 0 || static_cast<std::size_t>(s_boundTexId) >= s_textures.size())
        return;
    PspTexture& t = s_textures[s_boundTexId];
    const int filter = blur ? GU_LINEAR : GU_NEAREST;
    const int wrap = clamp ? GU_CLAMP : GU_REPEAT;
    t.minFilter = filter;
    t.magFilter = filter;
    t.wrapU = wrap;
    t.wrapV = wrap;
    if (s_appliedTexId == s_boundTexId)
        s_appliedTexId = -1;
}

#if PLATFORM_TEXTURE_QUALITY_CONTROLS
void renderApplyTextureQuality(bool blur, int, bool, int)
{
    if (s_boundTexId <= 0 || static_cast<std::size_t>(s_boundTexId) >= s_textures.size())
        return;
    PspTexture& t = s_textures[s_boundTexId];
    const int filter = blur ? GU_LINEAR : GU_NEAREST;
    t.minFilter = filter;
    t.magFilter = filter;
    if (s_appliedTexId == s_boundTexId)
        s_appliedTexId = -1;
}
#endif

int renderGetMaxAnisotropy() { return 1; }
int renderGetMaxSamples() { return 0; }
bool renderTextureBeginUpload(int, int, int, int, bool, bool, bool, bool) { return true; }

bool renderTextureIsValid(int texture)
{
    return texture > 0 &&
           static_cast<std::size_t>(texture) < s_textures.size() &&
           s_textures[texture].inUse &&
           s_textures[texture].valid;
}

void renderResetResources()
{
    if (s_guInitialized && s_listActive)
    {
        sceGuFinish();
        s_listActive = false;
        waitGeIdleAndDrain();
    }

    s_pspCurrentRecordingList = 0;
    for (auto& dl : s_pspLists)
        dl.clear();
    s_pspLists.clear();

    for (std::size_t i = 1; i < s_staticVbos.size(); ++i)
    {
        if (s_staticVbos[i].data)
            scheduleFreeVbo(s_staticVbos[i].data, s_staticVbos[i].byteSize);
        s_staticVbos[i] = PspStaticVbo{};
    }
    s_staticVbos.clear();
#if PLATFORM_MODEL_PERSISTENT_MESH
    s_persistentMeshes.clear();
#endif

    for (std::size_t i = 1; i < s_textures.size(); ++i)
    {
        if (s_textures[i].data)
            scheduleFree(s_textures[i].data, s_textures[i].inVram);
        s_textures[i] = PspTexture{};
    }
    s_textures.clear();
    drainDeferredFrees();

    s_boundTexId = 0;
    s_appliedTexId = -1;
    s_blendSrc = s_blendDst = -1;
    s_depthFunc = s_alphaFunc = -1;
    s_alphaRef = -1;
    s_fogDirty = true;
    resetMatrixStacks();

    if (s_guInitialized)
    {
        sceGuStart(GU_DIRECT, geListUncached());
        s_listActive = true;
        reapplyCachedGuState();
    }
}

void renderFogf(RenderFogParameter parameter, float value)
{
    switch (parameter)
    {
        case RenderFogParameter::Density:
            if (s_fogDensity != value) { s_fogDensity = value; s_fogDirty = true; }
            break;
        case RenderFogParameter::Start:
            if (s_fogStart != value) { s_fogStart = value; s_fogDirty = true; }
            break;
        case RenderFogParameter::End:
            if (s_fogEnd != value) { s_fogEnd = value; s_fogDirty = true; }
            break;
        default:
            break;
    }
}

void renderFogi(RenderFogParameter parameter, RenderFogMode value)
{
    if (parameter == RenderFogParameter::Mode && s_fogMode != value)
    {
        s_fogMode = value;
        s_fogDirty = true;
    }
}

void renderFogColor(const float* values)
{
    if (!values)
        return;
    const unsigned int c = packAbgr(values[0], values[1], values[2], 0.0f) & 0x00FFFFFFu;
    if (s_fogColor != c)
    {
        s_fogColor = c;
        s_fogDirty = true;
    }
}

void renderLightfv(int lightIndex, RenderLightParameter parameter, const float* values)
{
    if (!values || lightIndex < 0 || lightIndex >= 4 || !s_guInitialized)
        return;
    ensureListActive();
    switch (parameter)
    {
        case RenderLightParameter::Ambient:
            s_lightAmbient[lightIndex] = packAbgr(values[0], values[1], values[2], values[3]);
            sceGuLightColor(lightIndex, GU_AMBIENT, s_lightAmbient[lightIndex]);
            break;
        case RenderLightParameter::Diffuse:
            s_lightDiffuse[lightIndex] = packAbgr(values[0], values[1], values[2], values[3]);
            sceGuLightColor(lightIndex, GU_DIFFUSE, s_lightDiffuse[lightIndex]);
            break;
        case RenderLightParameter::Specular:
            s_lightSpecular[lightIndex] = packAbgr(values[0], values[1], values[2], values[3]);
            sceGuLightColor(lightIndex, GU_SPECULAR, s_lightSpecular[lightIndex]);
            break;
        case RenderLightParameter::Position:
        {
            const float* m = s_mvStack[s_mvTop].m;
            ScePspFVector3 v;
            if (values[3] == 0.0f)
            {
                v.x = m[0] * values[0] + m[4] * values[1] + m[8]  * values[2];
                v.y = m[1] * values[0] + m[5] * values[1] + m[9]  * values[2];
                v.z = m[2] * values[0] + m[6] * values[1] + m[10] * values[2];
                const float len = std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z);
                if (len > 1e-6f) { v.x /= len; v.y /= len; v.z /= len; }
                sceGuLight(lightIndex, GU_DIRECTIONAL, GU_AMBIENT_AND_DIFFUSE, &v);
            }
            else
            {
                v.x = m[0] * values[0] + m[4] * values[1] + m[8]  * values[2] + m[12] * values[3];
                v.y = m[1] * values[0] + m[5] * values[1] + m[9]  * values[2] + m[13] * values[3];
                v.z = m[2] * values[0] + m[6] * values[1] + m[10] * values[2] + m[14] * values[3];
                sceGuLight(lightIndex, GU_POINTLIGHT, GU_AMBIENT_AND_DIFFUSE, &v);
            }
            break;
        }
    }
}

void renderLightModelAmbient(const float* values)
{
    if (!values)
        return;
    s_modelAmbient = packAbgr(values[0], values[1], values[2], values[3]);
    if (!s_guInitialized)
        return;
    ensureListActive();
    sceGuAmbient(s_modelAmbient);
}

void renderColorMaterial(RenderFace, RenderColorMaterialMode mode)
{
    if (!s_guInitialized)
        return;
    ensureListActive();
    sceGuColorMaterial(mode == RenderColorMaterialMode::Ambient ? GU_AMBIENT : (GU_AMBIENT | GU_DIFFUSE));
}

void renderShadeModel(RenderShadeModel model)
{
    const int sm = (model == RenderShadeModel::Smooth) ? GU_SMOOTH : GU_FLAT;
    if (s_shadeModel == sm)
        return;
    s_shadeModel = sm;
    if (!s_guInitialized)
        return;
    ensureListActive();
    sceGuShadeModel(sm);
}

void renderClear(unsigned int mask)
{
    if (!s_guInitialized)
        return;
    ensureListActive();
    int guMask = 0;
    if (mask & RenderClearMask::Color) guMask |= GU_COLOR_BUFFER_BIT;
    if (mask & RenderClearMask::Depth) guMask |= GU_DEPTH_BUFFER_BIT;
    if (guMask != 0)
    {
        const bool needDepthUnmask = (mask & RenderClearMask::Depth) && !s_depthMaskEnabled;
        const bool needColorUnmask = (mask & RenderClearMask::Color) && (s_pixelMask != 0u);
        if (needDepthUnmask)
            sceGuDepthMask(GU_FALSE);
        if (needColorUnmask)
            sceGuPixelMask(0u);
        sceGuClearColor(s_clearColor);
        sceGuClearDepth(s_clearDepth);
        sceGuClear(guMask);
        if (needDepthUnmask)
            sceGuDepthMask(GU_TRUE);
        if (needColorUnmask)
            sceGuPixelMask(s_pixelMask);
    }
}

void renderFinishGpu()
{
    if (!s_guInitialized)
        return;
    flushListAndRestart();
}

void renderSubmitFrame() {}

void renderClearColor(float r, float g, float b, float a)
{
    s_clearColor = packAbgr(r, g, b, a);
    if (!s_guInitialized)
        return;
    ensureListActive();
    sceGuClearColor(s_clearColor);
}

void renderClearDepth(double depth)
{
    float d = static_cast<float>(depth);
    if (d < 0.0f) d = 0.0f;
    if (d > 1.0f) d = 1.0f;
    // Reversed-Z depth range (65535 -> 0)
    s_clearDepth = static_cast<unsigned int>((1.0f - d) * 65535.0f);
    if (!s_guInitialized)
        return;
    ensureListActive();
    sceGuClearDepth(s_clearDepth);
}

void renderPolygonOffset(float, float) {}
void renderLineWidth(float) {}

void renderViewport(int x, int y, int width, int height)
{
    s_viewport[0] = x;
    s_viewport[1] = y;
    s_viewport[2] = width;
    s_viewport[3] = height;
    if (!s_guInitialized)
        return;
    ensureListActive();
    const int topY = kScreenH - (y + height);
    sceGuViewport((2048 - kScreenW / 2) + x + width / 2,
                  (2048 - kScreenH / 2) + topY + height / 2,
                  width, height);
    if (s_customScissorActive)
    {
        sceGuScissor(s_customScissor[0], s_customScissor[1], s_customScissor[2], s_customScissor[3]);
    }
    else
    {
        int sx = std::max(0, x);
        int sy = std::max(0, topY);
        int ex = std::min(kScreenW, x + width);
        int ey = std::min(kScreenH, topY + height);
        if (ex < sx) ex = sx;
        if (ey < sy) ey = sy;
        sceGuScissor(sx, sy, ex - sx, ey - sy);
    }
}

void renderGetViewport(int* values)
{
    if (!values)
        return;
    values[0] = s_viewport[0];
    values[1] = s_viewport[1];
    values[2] = s_viewport[2];
    values[3] = s_viewport[3];
}

void renderGetMatrix(RenderMatrixQuery query, float* values)
{
    if (!values)
        return;
    const Mat4f* src = &s_mvStack[s_mvTop];
    if (query == RenderMatrixQuery::Projection) src = &s_projStack[s_projTop];
    else if (query == RenderMatrixQuery::Texture) src = &s_texStack[s_texTop];
    std::memcpy(values, src->m, sizeof(float) * 16);
}

const unsigned char* renderGetString(RenderStringQuery query)
{
    switch (query)
    {
        case RenderStringQuery::Vendor:     return reinterpret_cast<const unsigned char*>("Sony");
        case RenderStringQuery::Renderer:   return reinterpret_cast<const unsigned char*>("PSP GE (sceGu)");
        case RenderStringQuery::Version:    return reinterpret_cast<const unsigned char*>("1.0");
        case RenderStringQuery::Extensions: return reinterpret_cast<const unsigned char*>("");
    }
    return reinterpret_cast<const unsigned char*>("");
}

bool renderSupportsFeature(RenderFeature) { return false; }
unsigned int renderGetError() { return 0; }
void renderFogHint(RenderHintMode) {}

void renderMatrixMode(RenderMatrixMode mode)
{
    s_matrixMode = mode;
}

void renderLoadIdentity()
{
    activeMatrix() = matIdentity();
    markActiveMatrixDirty();
}

void renderPushMatrix()
{
    if (s_pspCurrentRecordingList > 0)
    {
        PspDisplayCmd cmd;
        cmd.type = PspDisplayCmdType::PushMatrix;
        s_pspLists[s_pspCurrentRecordingList].commands.push_back(cmd);
        return;
    }
    switch (s_matrixMode)
    {
        case RenderMatrixMode::ModelView:
            if (s_mvTop + 1 < kModelViewStackSize)
            {
                s_mvStack[s_mvTop + 1] = s_mvStack[s_mvTop];
                ++s_mvTop;
            }
            break;
        case RenderMatrixMode::Projection:
            if (s_projTop + 1 < kProjectionStackSize)
            {
                s_projStack[s_projTop + 1] = s_projStack[s_projTop];
                ++s_projTop;
            }
            break;
        case RenderMatrixMode::Texture:
            if (s_texTop + 1 < kTextureStackSize)
            {
                s_texStack[s_texTop + 1] = s_texStack[s_texTop];
                ++s_texTop;
            }
            break;
    }
}

void renderPopMatrix()
{
    if (s_pspCurrentRecordingList > 0)
    {
        PspDisplayCmd cmd;
        cmd.type = PspDisplayCmdType::PopMatrix;
        s_pspLists[s_pspCurrentRecordingList].commands.push_back(cmd);
        return;
    }
    switch (s_matrixMode)
    {
        case RenderMatrixMode::ModelView:
            if (s_mvTop > 0) { --s_mvTop; s_modelDirty = true; }
            break;
        case RenderMatrixMode::Projection:
            if (s_projTop > 0) { --s_projTop; s_projDirty = true; }
            break;
        case RenderMatrixMode::Texture:
            if (s_texTop > 0) { --s_texTop; s_texMatDirty = true; }
            break;
    }
}

void renderTranslate(float x, float y, float z)
{
    if (s_pspCurrentRecordingList > 0)
    {
        PspDisplayCmd cmd;
        cmd.type = PspDisplayCmdType::Translate;
        cmd.data.translate = {x, y, z};
        s_pspLists[s_pspCurrentRecordingList].commands.push_back(cmd);
        return;
    }
    if (x == 0.0f && y == 0.0f && z == 0.0f)
        return;
    Mat4f& cur = activeMatrix();
    __asm__ volatile(
        "ulv.q  C000.q,  0(%0)\n"
        "ulv.q  C010.q, 16(%0)\n"
        "ulv.q  C020.q, 32(%0)\n"
        "ulv.q  C030.q, 48(%0)\n"
        "mtv    %1, S100\n"
        "mtv    %2, S101\n"
        "mtv    %3, S102\n"
        "vscl.q C110.q, C000.q, S100\n"
        "vscl.q C120.q, C010.q, S101\n"
        "vscl.q C130.q, C020.q, S102\n"
        "vadd.q C030.q, C030.q, C110.q\n"
        "vadd.q C030.q, C030.q, C120.q\n"
        "vadd.q C030.q, C030.q, C130.q\n"
        "usv.q  C030.q, 48(%0)\n"
        :
        : "r"(cur.m), "r"(x), "r"(y), "r"(z)
        : "memory"
    );
    markActiveMatrixDirty();
}

void renderRotate(float angle, float x, float y, float z)
{
    if (s_pspCurrentRecordingList > 0)
    {
        PspDisplayCmd cmd;
        cmd.type = PspDisplayCmdType::Rotate;
        cmd.data.rotate = {angle, x, y, z};
        s_pspLists[s_pspCurrentRecordingList].commands.push_back(cmd);
        return;
    }
    if (angle == 0.0f)
        return;
    const float rad = angle * 0.017453292519943295f;
    const float c = std::cos(rad);
    const float s = std::sin(rad);
    Mat4f& cur = activeMatrix();
    // VFPU fast paths for pure cardinal axis rotations (99% of Minecraft calls).
    if (y == 0.0f && z == 0.0f && x != 0.0f)
    {
        const float ss = (x > 0.0f) ? s : -s;
        __asm__ volatile(
            "ulv.q  C010.q, 16(%0)\n"
            "ulv.q  C020.q, 32(%0)\n"
            "mtv    %1, S100\n"
            "mtv    %2, S101\n"
            "vscl.q C110.q, C010.q, S100\n"
            "vscl.q C120.q, C020.q, S101\n"
            "vadd.q C110.q, C110.q, C120.q\n"
            "vscl.q C120.q, C020.q, S100\n"
            "vscl.q C130.q, C010.q, S101\n"
            "vsub.q C120.q, C120.q, C130.q\n"
            "usv.q  C110.q, 16(%0)\n"
            "usv.q  C120.q, 32(%0)\n"
            : : "r"(cur.m), "r"(c), "r"(ss) : "memory"
        );
        markActiveMatrixDirty();
        return;
    }
    if (x == 0.0f && z == 0.0f && y != 0.0f)
    {
        const float ss = (y > 0.0f) ? s : -s;
        __asm__ volatile(
            "ulv.q  C000.q,  0(%0)\n"
            "ulv.q  C020.q, 32(%0)\n"
            "mtv    %1, S100\n"
            "mtv    %2, S101\n"
            "vscl.q C110.q, C000.q, S100\n"
            "vscl.q C120.q, C020.q, S101\n"
            "vsub.q C110.q, C110.q, C120.q\n"
            "vscl.q C120.q, C020.q, S100\n"
            "vscl.q C130.q, C000.q, S101\n"
            "vadd.q C120.q, C120.q, C130.q\n"
            "usv.q  C110.q,  0(%0)\n"
            "usv.q  C120.q, 32(%0)\n"
            : : "r"(cur.m), "r"(c), "r"(ss) : "memory"
        );
        markActiveMatrixDirty();
        return;
    }
    if (x == 0.0f && y == 0.0f && z != 0.0f)
    {
        const float ss = (z > 0.0f) ? s : -s;
        __asm__ volatile(
            "ulv.q  C000.q,  0(%0)\n"
            "ulv.q  C010.q, 16(%0)\n"
            "mtv    %1, S100\n"
            "mtv    %2, S101\n"
            "vscl.q C110.q, C000.q, S100\n"
            "vscl.q C120.q, C010.q, S101\n"
            "vadd.q C110.q, C110.q, C120.q\n"
            "vscl.q C120.q, C010.q, S100\n"
            "vscl.q C130.q, C000.q, S101\n"
            "vsub.q C120.q, C120.q, C130.q\n"
            "usv.q  C110.q,  0(%0)\n"
            "usv.q  C120.q, 16(%0)\n"
            : : "r"(cur.m), "r"(c), "r"(ss) : "memory"
        );
        markActiveMatrixDirty();
        return;
    }
    const float len = std::sqrt(x * x + y * y + z * z);
    if (len < 1e-6f)
        return;
    x /= len; y /= len; z /= len;
    const float t = 1.0f - c;
    Mat4f r = matIdentity();
    r.m[0]  = x * x * t + c;     r.m[4] = x * y * t - z * s; r.m[8]  = x * z * t + y * s;
    r.m[1]  = y * x * t + z * s; r.m[5] = y * y * t + c;     r.m[9]  = y * z * t - x * s;
    r.m[2]  = x * z * t - y * s; r.m[6] = y * z * t + x * s; r.m[10] = z * z * t + c;
    cur = matMul(cur, r);
    markActiveMatrixDirty();
}

void renderScale(float x, float y, float z)
{
    if (s_pspCurrentRecordingList > 0)
    {
        PspDisplayCmd cmd;
        cmd.type = PspDisplayCmdType::Scale;
        cmd.data.scale = {x, y, z};
        s_pspLists[s_pspCurrentRecordingList].commands.push_back(cmd);
        return;
    }
    if (x == 1.0f && y == 1.0f && z == 1.0f)
        return;
    Mat4f& cur = activeMatrix();
    __asm__ volatile(
        "ulv.q  C000.q,  0(%0)\n"
        "ulv.q  C010.q, 16(%0)\n"
        "ulv.q  C020.q, 32(%0)\n"
        "mtv    %1, S100\n"
        "mtv    %2, S101\n"
        "mtv    %3, S102\n"
        "vscl.q C000.q, C000.q, S100\n"
        "vscl.q C010.q, C010.q, S101\n"
        "vscl.q C020.q, C020.q, S102\n"
        "usv.q  C000.q,  0(%0)\n"
        "usv.q  C010.q, 16(%0)\n"
        "usv.q  C020.q, 32(%0)\n"
        :
        : "r"(cur.m), "r"(x), "r"(y), "r"(z)
        : "memory"
    );
    markActiveMatrixDirty();
}

void renderScaleDouble(double x, double y, double z)
{
    renderScale(static_cast<float>(x), static_cast<float>(y), static_cast<float>(z));
}

void renderFrustum(double left, double right, double bottom, double top, double nearValue, double farValue)
{
    struct FrustumCacheEntry
    {
        bool valid = false;
        double l = 0.0, r = 0.0, b = 0.0, t = 0.0, n = 0.0, fa = 0.0;
        Mat4f mat{};
    };
    static FrustumCacheEntry s_cache[2];
    static int s_cacheSlot = 0;

    for (int i = 0; i < 2; ++i)
    {
        const FrustumCacheEntry& e = s_cache[i];
        if (e.valid && e.l == left && e.r == right && e.b == bottom &&
            e.t == top && e.n == nearValue && e.fa == farValue)
        {
            activeMatrix() = matMul(activeMatrix(), e.mat);
            markActiveMatrixDirty();
            return;
        }
    }

    const float l = static_cast<float>(left);
    const float r = static_cast<float>(right);
    const float b = static_cast<float>(bottom);
    const float t = static_cast<float>(top);
    const float n = static_cast<float>(nearValue);
    const float fa = static_cast<float>(farValue);
    const float rl = r - l;
    const float tb = t - b;
    const float fn = fa - n;
    if (std::fabs(rl) < 1e-7f || std::fabs(tb) < 1e-7f || std::fabs(fn) < 1e-7f)
        return;
    Mat4f f{};
    f.m[0]  = (2.0f * n) / rl;
    f.m[5]  = (2.0f * n) / tb;
    f.m[8]  = (r + l) / rl;
    f.m[9]  = (t + b) / tb;
    f.m[10] = -(fa + n) / fn;
    f.m[11] = -1.0f;
    f.m[14] = (-2.0f * fa * n) / fn;
    s_cache[s_cacheSlot] = { true, left, right, bottom, top, nearValue, farValue, f };
    s_cacheSlot ^= 1;
    activeMatrix() = matMul(activeMatrix(), f);
    markActiveMatrixDirty();
}

void renderOrtho(double left, double right, double bottom, double top, double nearValue, double farValue)
{
    const float l = static_cast<float>(left);
    const float r = static_cast<float>(right);
    const float b = static_cast<float>(bottom);
    const float t = static_cast<float>(top);
    const float n = static_cast<float>(nearValue);
    const float fa = static_cast<float>(farValue);
    const float rl = r - l;
    const float tb = t - b;
    const float fn = fa - n;
    if (std::fabs(rl) < 1e-7f || std::fabs(tb) < 1e-7f || std::fabs(fn) < 1e-7f)
        return;
    Mat4f o = matIdentity();
    o.m[0]  = 2.0f / rl;
    o.m[5]  = 2.0f / tb;
    o.m[10] = -2.0f / fn;
    o.m[12] = -(r + l) / rl;
    o.m[13] = -(t + b) / tb;
    o.m[14] = -(fa + n) / fn;
    activeMatrix() = matMul(activeMatrix(), o);
    markActiveMatrixDirty();
}

void renderGenerateOcclusionQueries(int count, int* queries)
{
    if (!queries) return;
    for (int i = 0; i < count; ++i) queries[i] = 0;
}
void renderBeginOcclusionQuery(int) {}
void renderEndOcclusionQuery() {}
bool renderOcclusionQueryResultAvailable(int) { return true; }
unsigned int renderOcclusionQueryResult(int) { return 1u; }
void renderSetLegacyPresentationGamma(bool enabled)
{
    ensureLegacyLut();
    const bool changed = (s_legacyGammaEnabled != enabled);
    s_legacyGammaEnabled = enabled;
    if (changed)
        regradeAllPspTextures(enabled);
}

void renderPspSetScissor(int x, int y, int width, int height)
{
    int sx = std::max(0, std::min(kScreenW, x));
    int sy = std::max(0, std::min(kScreenH, y));
    int ex = std::max(sx, std::min(kScreenW, x + width));
    int ey = std::max(sy, std::min(kScreenH, y + height));
    s_customScissor[0] = sx;
    s_customScissor[1] = sy;
    s_customScissor[2] = ex - sx;
    s_customScissor[3] = ey - sy;
    s_customScissorActive = true;
    if (!s_guInitialized)
        return;
    ensureListActive();
    sceGuScissor(sx, sy, ex - sx, ey - sy);
    sceGuEnable(GU_SCISSOR_TEST);
}

void renderPspResetScissor()
{
    s_customScissorActive = false;
    if (!s_guInitialized)
        return;
    ensureListActive();
    const int x = s_viewport[0];
    const int y = s_viewport[1];
    const int w = s_viewport[2];
    const int h = s_viewport[3];
    const int topY = kScreenH - (y + h);
    int sx = std::max(0, x);
    int sy = std::max(0, topY);
    int ex = std::min(kScreenW, x + w);
    int ey = std::min(kScreenH, topY + h);
    if (ex < sx) ex = sx;
    if (ey < sy) ey = sy;
    sceGuScissor(sx, sy, ex - sx, ey - sy);
}

void renderPspSetLock30Fps(bool enabled)
{
    s_lock30Fps = enabled;
}

extern "C" void renderPspGetActiveMatrices(float outModelView[16], float outProjection[16])
{
    if (outModelView)
        std::memcpy(outModelView, s_mvStack[s_mvTop].m, 16 * sizeof(float));
    if (outProjection)
        std::memcpy(outProjection, s_projStack[s_projTop].m, 16 * sizeof(float));
}

bool renderPspGetLock30Fps()
{
    return s_lock30Fps;
}

static void* s_dialogVramBackup = nullptr;
static std::size_t s_dialogVramBackupBytes = 0;

void* renderPspSuspendGuForDialog()
{
    if (!s_guInitialized)
        return nullptr;
    if (s_listActive)
    {
        sceGuFinish();
        s_listActive = false;
        waitGeIdleAndDrain();
    }

    // Backup the EDRAM texture region that 32-bit GU_PSM_8888 double-buffers
    // (+ 16-bit depth buffer at 0x110000..0x154000) will overlap during XMB netconf.
    if (s_edramBase != 0 && s_edramSize > kTexVramOffset)
    {
        std::size_t backupBytes = static_cast<std::size_t>(kFbSize) * 2u; // 544 KB
        const std::size_t maxAvail = s_edramSize - kTexVramOffset;
        if (backupBytes > maxAvail)
            backupBytes = maxAvail;
        if (s_dialogVramBackup != nullptr)
        {
            std::free(s_dialogVramBackup);
            s_dialogVramBackup = nullptr;
            s_dialogVramBackupBytes = 0;
        }
        s_dialogVramBackup = std::malloc(backupBytes);
        if (s_dialogVramBackup == nullptr && backupBytes > static_cast<std::size_t>(kFbSize))
        {
            backupBytes = static_cast<std::size_t>(kFbSize); // 272 KB fallback (fb1_32 overlap)
            s_dialogVramBackup = std::malloc(backupBytes);
        }
        if (s_dialogVramBackup != nullptr)
        {
            const void* vramSrc = uncachedPtr(reinterpret_cast<void*>(s_edramBase + kTexVramOffset));
            std::memcpy(s_dialogVramBackup, vramSrc, backupBytes);
            s_dialogVramBackupBytes = backupBytes;
        }
    }

    // Switch framebuffer temporarily to 32-bit GU_PSM_8888 required by real PSP XMB dialogs.
    // Blank display and clear both 32-bit buffers before showing so no 16-bit/texture garbage flashes.
    sceDisplayWaitVblankStart();
    sceGuDisplay(GU_FALSE);
    sceGuStart(GU_DIRECT, geListUncached());
    sceGuDrawBuffer(GU_PSM_8888, reinterpret_cast<void*>(0), kBufW);
    sceGuDispBuffer(kScreenW, kScreenH, reinterpret_cast<void*>(static_cast<std::uintptr_t>(kBufW * kScreenH * 4)), kBufW);
    sceGuDepthBuffer(reinterpret_cast<void*>(static_cast<std::uintptr_t>(kBufW * kScreenH * 8)), kBufW);
    sceGuClearColor(0xFF101010u);
    sceGuClear(GU_COLOR_BUFFER_BIT);
    sceGuFinish();
    sceGuSync(0, 0);
    sceGuSwapBuffers();
    sceGuStart(GU_DIRECT, geListUncached());
    sceGuClearColor(0xFF101010u);
    sceGuClear(GU_COLOR_BUFFER_BIT);
    sceGuFinish();
    sceGuSync(0, 0);
    sceDisplayWaitVblankStart();
    sceGuDisplay(GU_TRUE);
    return geListUncached();
}

void renderPspResumeGuAfterDialog()
{
    if (!s_guInitialized)
        return;
    sceGuSync(0, 0);

    sceDisplayWaitVblankStart();
    sceGuDisplay(GU_FALSE);
    // Restore EDRAM texture slice from RAM backup before resuming 16-bit rendering.
    if (s_dialogVramBackup != nullptr && s_dialogVramBackupBytes > 0 && s_edramBase != 0)
    {
        void* vramDst = uncachedPtr(reinterpret_cast<void*>(s_edramBase + kTexVramOffset));
        std::memcpy(vramDst, s_dialogVramBackup, s_dialogVramBackupBytes);
        std::free(s_dialogVramBackup);
        s_dialogVramBackup = nullptr;
        s_dialogVramBackupBytes = 0;
    }

    if (!s_listActive)
    {
        sceGuStart(GU_DIRECT, geListUncached());
        s_listActive = true;
    }
    applyInitialGuState();
    sceGuClearColor(0xFF000000u);
    sceGuClear(GU_COLOR_BUFFER_BIT);
    sceGuFinish();
    sceGuSync(0, 0);
    sceGuSwapBuffers();
    sceGuStart(GU_DIRECT, geListUncached());
    sceGuClearColor(0xFF000000u);
    sceGuClear(GU_COLOR_BUFFER_BIT);
    sceGuFinish();
    sceGuSync(0, 0);
    sceGuTexFlush();
    s_appliedTexId = -1;
    s_appliedMinFilter = s_appliedMagFilter = -1;
    s_appliedWrapU = s_appliedWrapV = -1;
    sceDisplayWaitVblankStart();
    sceGuDisplay(GU_TRUE);
    sceGuStart(GU_DIRECT, geListUncached());
    s_listActive = true;
    s_blendSrc = s_blendDst = -1;
    s_depthFunc = s_alphaFunc = -1;
    s_alphaRef = -1;
    s_fogDirty = true;
    s_projDirty = true;
    s_modelDirty = true;
    s_modelIsScaled32 = false;
    s_texMatDirty = true;
    s_colorDirtyOnGu = true;
    reapplyCachedGuState();
}
bool renderCopyFramebufferToBoundTexture(int, int, int width, int height) { return width > 0 && height > 0; }

// ── Mesh Capture / Static VBO / Immediate Draw ──
bool renderCaptureInterleaved(const RenderInterleavedMesh& mesh, RenderCapturedMesh& out, bool append)
{
    if (mesh.data == nullptr || mesh.stride <= 0 || mesh.count <= 0)
        return false;
    if (!append)
        out.clear();

    const bool compact24 = (!mesh.hasNormals && !mesh.positionShort && mesh.stride == 32 &&
                            (!mesh.hasTexture || mesh.texCoordOffset == 12) &&
                            (!mesh.hasColor || mesh.colorOffset == 20));
    const bool bakeCompactBrightness = compact24 && mesh.hasBrightness && s_lightmapValid;
    const bool targetHasColor = mesh.hasColor || bakeCompactBrightness;
    const int targetColorOffset = targetHasColor ? (mesh.hasColor ? mesh.colorOffset : 20) : 0;
    const int targetStride = compact24 ? 24 : mesh.stride;
    const bool targetHasBrightness = compact24 ? false : mesh.hasBrightness;
    const int targetBrightnessOffset = compact24 ? 0 : mesh.brightnessOffset;

    if (!out.empty() && (out.stride != targetStride || out.primitive != mesh.primitive ||
        out.positionShort != mesh.positionShort ||
        out.hasTexture != mesh.hasTexture || (mesh.hasTexture && out.texCoordOffset != mesh.texCoordOffset) ||
        out.hasColor != targetHasColor || (targetHasColor && out.colorOffset != targetColorOffset) ||
        out.hasNormals != mesh.hasNormals || (mesh.hasNormals && out.normalOffset != mesh.normalOffset) ||
        out.hasBrightness != targetHasBrightness || (targetHasBrightness && out.brightnessOffset != targetBrightnessOffset)))
        return false;

    if (out.empty())
    {
        out.stride = targetStride;
        out.primitive = mesh.primitive;
        out.positionShort = mesh.positionShort;
        out.hasTexture = mesh.hasTexture;
        out.texCoordOffset = mesh.texCoordOffset;
        out.hasColor = targetHasColor;
        out.colorOffset = targetColorOffset;
        out.hasNormals = mesh.hasNormals;
        out.normalOffset = mesh.normalOffset;
        out.hasBrightness = targetHasBrightness;
        out.brightnessOffset = targetBrightnessOffset;
    }

    if (compact24)
    {
        const std::int32_t* src = reinterpret_cast<const std::int32_t*>(
            static_cast<const unsigned char*>(mesh.data) + static_cast<std::size_t>(mesh.first) * mesh.stride);
        const std::size_t old = out.raw.size();
        out.raw.resize(old + static_cast<std::size_t>(mesh.count) * 6u);
        std::int32_t* dst = out.raw.data() + old;
        for (int i = 0; i < mesh.count; ++i)
        {
            dst[0] = src[0]; dst[1] = src[1]; dst[2] = src[2];
            dst[3] = src[3]; dst[4] = src[4];
            if (bakeCompactBrightness)
            {
                const std::uint32_t baseCol = mesh.hasColor
                    ? static_cast<std::uint32_t>(src[5])
                    : 0xFFFFFFFFu;
                dst[5] = static_cast<std::int32_t>(pspApplyPackedBrightness(baseCol, src[7]));
            }
            else
            {
                dst[5] = src[5];
            }
            src += 8;
            dst += 6;
        }
        out.vertexCount += mesh.count;
        return true;
    }

    const unsigned char* src = static_cast<const unsigned char*>(mesh.data) + static_cast<std::size_t>(mesh.first) * mesh.stride;
    const std::size_t bytes = static_cast<std::size_t>(mesh.count) * static_cast<std::size_t>(mesh.stride);
    const std::size_t old = out.raw.size();
    out.raw.resize(old + (bytes + 3u) / 4u);
    std::memcpy(reinterpret_cast<unsigned char*>(out.raw.data()) + old * 4u, src, bytes);
    out.vertexCount += mesh.count;
    return true;
}

void renderReleaseCapturedVbo(RenderCapturedMesh& mesh)
{
    if (mesh.pspVbo != 0)
    {
        const unsigned int id = mesh.pspVbo;
        mesh.pspVbo = 0;
        if (id < s_staticVbos.size() && s_staticVbos[id].inUse)
        {
            if (s_staticVbos[id].data)
                scheduleFreeVbo(s_staticVbos[id].data, s_staticVbos[id].byteSize);
            s_staticVbos[id] = PspStaticVbo{};
        }
    }
}


// Inset single-tile UVs by 0.125 texel (16 units in 0..32768) toward triangle
// center to eliminate distant hairline seams / neighbor-tile bleed on PSP GE
// and PPSSPP upscaling while keeping textures crisp up close.
static inline void pspInsetTriangleCompactUv(CompactTerrainVertex* tri)
{
    int uMin = tri[0].u, uMax = tri[0].u;
    int vMin = tri[0].v, vMax = tri[0].v;
    for (int k = 1; k < 3; ++k)
    {
        if (tri[k].u < uMin) uMin = tri[k].u;
        if (tri[k].u > uMax) uMax = tri[k].u;
        if (tri[k].v < vMin) vMin = tri[k].v;
        if (tri[k].v > vMax) vMax = tri[k].v;
    }
    constexpr int kInset = 16;
    if (uMax - uMin > kInset * 4 && uMax - uMin <= 2048)
    {
        const int uMid = (uMin + uMax) >> 1;
        for (int k = 0; k < 3; ++k)
            tri[k].u = static_cast<std::uint16_t>(
                tri[k].u < uMid ? tri[k].u + kInset : (tri[k].u > uMid ? tri[k].u - kInset : tri[k].u));
    }
    if (vMax - vMin > kInset * 4 && vMax - vMin <= 2048)
    {
        const int vMid = (vMin + vMax) >> 1;
        for (int k = 0; k < 3; ++k)
            tri[k].v = static_cast<std::uint16_t>(
                tri[k].v < vMid ? tri[k].v + kInset : (tri[k].v > vMid ? tri[k].v - kInset : tri[k].v));
    }
}

void renderUploadCapturedVbo(RenderCapturedMesh& mesh)
{
    if (mesh.vertexCount <= 0 || mesh.raw.empty())
    {
        renderReleaseCapturedVbo(mesh);
        return;
    }

    renderReleaseCapturedVbo(mesh);

    const unsigned char* srcBase = reinterpret_cast<const unsigned char*>(mesh.raw.data());
    bool expandQuads = false;
    bool closeLoop = false;
    const int guPrim = primitiveToGu(mesh.primitive, expandQuads, closeLoop);

    // Try compact 12-byte terrain vertex (GU_TEXTURE_16BIT | GU_COLOR_5650 | GU_VERTEX_16BIT)
    // Only when: Triangles, textured, colored, no normals, float positions in [-31, 31],
    // UVs in [0, 1], and ALL vertex alphas are 0xFF (since COLOR_5650 has no alpha).
    bool useCompact16 = (guPrim == GU_TRIANGLES && !expandQuads &&
                         mesh.hasTexture && mesh.hasColor && !mesh.hasNormals && !mesh.positionShort);
    if (useCompact16)
    {
        for (int i = 0; i < mesh.vertexCount; ++i)
        {
            const unsigned char* v = srcBase + static_cast<std::size_t>(i) * mesh.stride;
            unsigned int abgr = 0;
            std::memcpy(&abgr, v + mesh.colorOffset, 4);
            if ((abgr >> 24) != 0xFFu) { useCompact16 = false; break; }
            const float* uv = reinterpret_cast<const float*>(v + mesh.texCoordOffset);
            if (!(uv[0] >= 0.0f && uv[0] <= 1.0f && uv[1] >= 0.0f && uv[1] <= 1.0f))
            {
                useCompact16 = false;
                break;
            }
            const float* p = reinterpret_cast<const float*>(v + mesh.positionOffset);
            if (!(p[0] >= -31.0f && p[0] <= 31.0f &&
                  p[1] >= -31.0f && p[1] <= 31.0f &&
                  p[2] >= -31.0f && p[2] <= 31.0f))
            {
                useCompact16 = false;
                break;
            }
        }
    }

    if (useCompact16)
    {
        const std::size_t byteSize = static_cast<std::size_t>(mesh.vertexCount) * sizeof(CompactTerrainVertex);
        CompactTerrainVertex* dst = static_cast<CompactTerrainVertex*>(vboAlloc(byteSize));
        if (!dst)
            return;
        for (int i = 0; i < mesh.vertexCount; ++i)
        {
            const unsigned char* v = srcBase + static_cast<std::size_t>(i) * mesh.stride;
            const float* uv = reinterpret_cast<const float*>(v + mesh.texCoordOffset);
            unsigned int abgr = 0;
            std::memcpy(&abgr, v + mesh.colorOffset, 4);
            const float* p = reinterpret_cast<const float*>(v + mesh.positionOffset);

            int iu = static_cast<int>(uv[0] * 32768.0f + 0.5f);
            int iv = static_cast<int>(uv[1] * 32768.0f + 0.5f);
            if (iu > 32767) iu = 32767;
            if (iv > 32767) iv = 32767;

            dst[i].u = static_cast<std::uint16_t>(iu);
            dst[i].v = static_cast<std::uint16_t>(iv);
            if (s_legacyGammaEnabled && s_legacyLutBuilt)
            {
                const unsigned int r = s_legacyLut[abgr & 0xFFu];
                const unsigned int g = s_legacyLut[(abgr >> 8) & 0xFFu];
                const unsigned int b = s_legacyLut[(abgr >> 16) & 0xFFu];
                abgr = (abgr & 0xFF000000u) | r | (g << 8) | (b << 16);
            }
            dst[i].color565 = pack565FromAbgr(abgr);
            const float sx = p[0] * 1024.0f;
            const float sy = p[1] * 1024.0f;
            const float sz = p[2] * 1024.0f;
            dst[i].x = static_cast<std::int16_t>(sx >= 0.0f ? sx + 0.5f : sx - 0.5f);
            dst[i].y = static_cast<std::int16_t>(sy >= 0.0f ? sy + 0.5f : sy - 0.5f);
            dst[i].z = static_cast<std::int16_t>(sz >= 0.0f ? sz + 0.5f : sz - 0.5f);
        }
        for (int i = 0; i + 2 < mesh.vertexCount; i += 3)
            pspInsetTriangleCompactUv(dst + i);
        sceKernelDcacheWritebackRange(dst, static_cast<unsigned int>(byteSize));

        const unsigned int id = allocStaticVboSlot();
        PspStaticVbo& vbo = s_staticVbos[id];
        vbo.data = dst;
        vbo.byteSize = byteSize;
        vbo.vertexCount = mesh.vertexCount;
        vbo.stride = static_cast<int>(sizeof(CompactTerrainVertex));
        vbo.vtype = GU_TEXTURE_16BIT | GU_COLOR_5650 | GU_VERTEX_16BIT | GU_TRANSFORM_3D;
        vbo.guPrim = GU_TRIANGLES;
        vbo.compact16 = true;
        vbo.hasTexture = true;
        vbo.hasColor = true;
        vbo.hasNormals = false;
        mesh.pspVbo = id;
        std::vector<std::int32_t>().swap(mesh.raw);
        return;
    }

    // General float GE vertex path
    int outCount = mesh.vertexCount;
    if (expandQuads)
        outCount = (mesh.vertexCount / 4) * 6;
    else if (closeLoop && mesh.vertexCount >= 2)
        outCount = mesh.vertexCount + 1;
    if (outCount <= 0)
        return;

    int vtype = 0, outStride = 0, offCol = 0, offNorm = 0, offPos = 0;
    computeFloatGeLayout(mesh.hasTexture, mesh.hasColor, mesh.hasNormals,
                         vtype, outStride, offCol, offNorm, offPos);

    const std::size_t byteSize = static_cast<std::size_t>(outCount) * static_cast<std::size_t>(outStride);
    unsigned char* dst = static_cast<unsigned char*>(vboAlloc(byteSize));
    if (!dst)
        return;

    if (expandQuads)
    {
        static const int kQuadIdx[6] = {0, 1, 2, 0, 2, 3};
        const int quadCount = mesh.vertexCount / 4;
        for (int q = 0; q < quadCount; ++q)
        {
            for (int k = 0; k < 6; ++k)
            {
                const int si = q * 4 + kQuadIdx[k];
                const int di = q * 6 + k;
                writeFloatGeVertex(dst + static_cast<std::size_t>(di) * outStride,
                                   srcBase + static_cast<std::size_t>(si) * mesh.stride,
                                   mesh.positionShort, mesh.positionOffset,
                                   mesh.hasTexture, mesh.texCoordOffset,
                                   mesh.hasColor, mesh.colorOffset,
                                   mesh.hasNormals, mesh.normalOffset,
                                   offCol, offNorm, offPos);
            }
        }
    }
    else
    {
        for (int i = 0; i < mesh.vertexCount; ++i)
        {
            writeFloatGeVertex(dst + static_cast<std::size_t>(i) * outStride,
                               srcBase + static_cast<std::size_t>(i) * mesh.stride,
                               mesh.positionShort, mesh.positionOffset,
                               mesh.hasTexture, mesh.texCoordOffset,
                               mesh.hasColor, mesh.colorOffset,
                               mesh.hasNormals, mesh.normalOffset,
                               offCol, offNorm, offPos);
        }
        if (closeLoop && mesh.vertexCount >= 2)
        {
            std::memcpy(dst + static_cast<std::size_t>(mesh.vertexCount) * outStride, dst, static_cast<std::size_t>(outStride));
        }
    }

    sceKernelDcacheWritebackRange(dst, static_cast<unsigned int>(byteSize));

    const unsigned int id = allocStaticVboSlot();
    PspStaticVbo& vbo = s_staticVbos[id];
    vbo.data = dst;
    vbo.byteSize = byteSize;
    vbo.vertexCount = outCount;
    vbo.stride = outStride;
    vbo.vtype = vtype;
    vbo.guPrim = guPrim;
    vbo.compact16 = false;
    vbo.hasTexture = mesh.hasTexture;
    vbo.hasColor = mesh.hasColor;
    vbo.hasNormals = mesh.hasNormals;
    mesh.pspVbo = id;
    std::vector<std::int32_t>().swap(mesh.raw);
}

bool renderUploadPspBucketsCompact16(const RenderCapturedMesh& src,
                                     const std::uint8_t* primBuckets,
                                     int primTotal,
                                     const int bucketFirst[7],
                                     RenderCapturedMesh& outMesh)
{
    if (primTotal <= 0 || !primBuckets || src.empty() ||
        src.primitive != RenderPrimitive::Triangles ||
        src.positionShort || src.hasNormals ||
        !src.hasTexture || !src.hasColor || src.stride <= 0 ||
        src.vertexCount != primTotal * 3)
        return false;

    const int totalVerts = primTotal * 3;
    const std::size_t byteSize = static_cast<std::size_t>(totalVerts) * sizeof(CompactTerrainVertex);
    CompactTerrainVertex* dst = static_cast<CompactTerrainVertex*>(vboAlloc(byteSize));
    if (!dst)
        return false;

    const unsigned char* srcBase = reinterpret_cast<const unsigned char*>(src.raw.data());
    int writeVert[7];
    for (int b = 0; b < 7; ++b)
        writeVert[b] = bucketFirst[b];

    const bool applyLegacy = (s_legacyGammaEnabled && s_legacyLutBuilt);
    const int texOff = src.texCoordOffset;
    const int colOff = src.colorOffset;
    const int posOff = src.positionOffset;
    const std::size_t srcStride = static_cast<std::size_t>(src.stride);

    for (int p = 0; p < primTotal; ++p)
    {
        const int b = primBuckets[p];
        if (b < 0 || b >= 7 || writeVert[b] + 3 > totalVerts)
        {
            vboRecycle(dst, byteSize);
            return false;
        }
        CompactTerrainVertex* triDst = dst + writeVert[b];
        writeVert[b] += 3;
        const int baseVert = p * 3;
        for (int k = 0; k < 3; ++k)
        {
            const unsigned char* v = srcBase + static_cast<std::size_t>(baseVert + k) * srcStride;
            unsigned int abgr = 0;
            std::memcpy(&abgr, v + colOff, 4);
            if ((abgr >> 24) != 0xFFu)
            {
                vboRecycle(dst, byteSize);
                return false;
            }
            const float* uv = reinterpret_cast<const float*>(v + texOff);
            if (!(uv[0] >= 0.0f && uv[0] <= 1.0f && uv[1] >= 0.0f && uv[1] <= 1.0f))
            {
                vboRecycle(dst, byteSize);
                return false;
            }
            const float* pos = reinterpret_cast<const float*>(v + posOff);
            if (!(pos[0] >= -31.0f && pos[0] <= 31.0f &&
                  pos[1] >= -31.0f && pos[1] <= 31.0f &&
                  pos[2] >= -31.0f && pos[2] <= 31.0f))
            {
                vboRecycle(dst, byteSize);
                return false;
            }
            int iu = static_cast<int>(uv[0] * 32768.0f + 0.5f);
            int iv = static_cast<int>(uv[1] * 32768.0f + 0.5f);
            if (iu > 32767) iu = 32767;
            if (iv > 32767) iv = 32767;
            triDst[k].u = static_cast<std::uint16_t>(iu);
            triDst[k].v = static_cast<std::uint16_t>(iv);
            if (applyLegacy)
            {
                const unsigned int r = s_legacyLut[abgr & 0xFFu];
                const unsigned int g = s_legacyLut[(abgr >> 8) & 0xFFu];
                const unsigned int bl = s_legacyLut[(abgr >> 16) & 0xFFu];
                abgr = (abgr & 0xFF000000u) | r | (g << 8) | (bl << 16);
            }
            triDst[k].color565 = pack565FromAbgr(abgr);
            const float sx = pos[0] * 1024.0f;
            const float sy = pos[1] * 1024.0f;
            const float sz = pos[2] * 1024.0f;
            triDst[k].x = static_cast<std::int16_t>(sx >= 0.0f ? sx + 0.5f : sx - 0.5f);
            triDst[k].y = static_cast<std::int16_t>(sy >= 0.0f ? sy + 0.5f : sy - 0.5f);
            triDst[k].z = static_cast<std::int16_t>(sz >= 0.0f ? sz + 0.5f : sz - 0.5f);
        }
        pspInsetTriangleCompactUv(triDst);
    }

    sceKernelDcacheWritebackRange(dst, static_cast<unsigned int>(byteSize));

    renderReleaseCapturedVbo(outMesh);
    outMesh.clear();
    std::vector<std::int32_t>().swap(outMesh.raw);
    outMesh.vertexCount = totalVerts;
    outMesh.stride = static_cast<int>(sizeof(CompactTerrainVertex));
    outMesh.primitive = RenderPrimitive::Triangles;
    outMesh.hasTexture = true;
    outMesh.hasColor = true;

    const unsigned int id = allocStaticVboSlot();
    PspStaticVbo& vbo = s_staticVbos[id];
    vbo.data = dst;
    vbo.byteSize = byteSize;
    vbo.vertexCount = totalVerts;
    vbo.stride = static_cast<int>(sizeof(CompactTerrainVertex));
    vbo.vtype = GU_TEXTURE_16BIT | GU_COLOR_5650 | GU_VERTEX_16BIT | GU_TRANSFORM_3D;
    vbo.guPrim = GU_TRIANGLES;
    vbo.compact16 = true;
    vbo.hasTexture = true;
    vbo.hasColor = true;
    vbo.hasNormals = false;
    outMesh.pspVbo = id;
    return true;
}


struct PspClipVert
{
    float u, v;
    unsigned int color;
    float x, y, z;
    float cx, cy, cz, cw;
};

struct PspClipOutVert
{
    float u, v;
    unsigned int color;
    float x, y, z;
};

static std::vector<PspClipOutVert> s_clipOut;

void renderPspPurgeVboPool()
{
    vboPoolPurge();
}

void renderPspTrimWorldPools()
{
    if (s_guInitialized)
    {
        if (s_listActive)
        {
            sceGuFinish();
            s_listActive = false;
        }
        waitGeIdleAndDrain();
    }
    vboPoolPurge();
    std::vector<PspClipOutVert>().swap(s_clipOut);
    std::vector<DeferredFree>().swap(s_deferredFrees);
    while (s_staticVbos.size() > 1 && !s_staticVbos.back().inUse)
        s_staticVbos.pop_back();
    s_staticVbos.shrink_to_fit();
    if (s_guInitialized)
    {
        sceGuStart(GU_DIRECT, geListUncached());
        s_listActive = true;
        reapplyCachedGuState();
    }
}

static inline float pspClipPlaneDist(const PspClipVert& v, int plane)
{
    switch (plane)
    {
        case 0:  return v.cz + 0.998f * v.cw; // near: slight guard inside z >= -w for 24-bit GE float
        case 1:  return v.cx + v.cw; // left:   x >= -w
        case 2:  return v.cw - v.cx; // right:  x <=  w
        case 3:  return v.cy + v.cw; // bottom: y >= -w
        default: return v.cw - v.cy; // top:    y <=  w
    }
}

static inline PspClipVert pspLerpClipVert(const PspClipVert& a, const PspClipVert& b, float t)
{
    const float inv = 1.0f - t;
    PspClipVert o;
    o.u = a.u * inv + b.u * t;
    o.v = a.v * inv + b.v * t;
    o.x = a.x * inv + b.x * t;
    o.y = a.y * inv + b.y * t;
    o.z = a.z * inv + b.z * t;
    o.cx = a.cx * inv + b.cx * t;
    o.cy = a.cy * inv + b.cy * t;
    o.cz = a.cz * inv + b.cz * t;
    o.cw = a.cw * inv + b.cw * t;
    const unsigned int ra = (a.color) & 0xFFu;
    const unsigned int ga = (a.color >> 8) & 0xFFu;
    const unsigned int ba = (a.color >> 16) & 0xFFu;
    const unsigned int aa = (a.color >> 24) & 0xFFu;
    const unsigned int rb = (b.color) & 0xFFu;
    const unsigned int gb = (b.color >> 8) & 0xFFu;
    const unsigned int bb = (b.color >> 16) & 0xFFu;
    const unsigned int ab = (b.color >> 24) & 0xFFu;
    const unsigned int r = static_cast<unsigned int>(ra * inv + rb * t + 0.5f);
    const unsigned int g = static_cast<unsigned int>(ga * inv + gb * t + 0.5f);
    const unsigned int bl = static_cast<unsigned int>(ba * inv + bb * t + 0.5f);
    const unsigned int al = static_cast<unsigned int>(aa * inv + ab * t + 0.5f);
    o.color = ((al & 0xFFu) << 24) | ((bl & 0xFFu) << 16) | ((g & 0xFFu) << 8) | (r & 0xFFu);
    return o;
}

static bool pspDrawNearSectionClipped(const PspStaticVbo& vbo, const int* firsts, const int* counts, int rangeCount)
{
    if (vbo.guPrim != GU_TRIANGLES)
        return false;
    const bool smallNonCompact = (!vbo.compact16 && vbo.vertexCount <= 512);
    if (!vbo.compact16 && !smallNonCompact)
        return false;

    // Exact section-local camera origin (for orthonormal terrain mv = [R | t], eyeL = -R^T * t) via VFPU.
    const Mat4f& mv = s_mvStack[s_mvTop];
    float eyeLX, eyeLY, eyeLZ;
    __asm__ volatile(
        "ulv.q  C000.q,  0(%3)\n"
        "ulv.q  C010.q, 16(%3)\n"
        "ulv.q  C020.q, 32(%3)\n"
        "ulv.q  C030.q, 48(%3)\n"
        "vdot.t S100, C000.t, C030.t\n"
        "vdot.t S101, C010.t, C030.t\n"
        "vdot.t S102, C020.t, C030.t\n"
        "vneg.t C100.t, C100.t\n"
        "mfv    %0, S100\n"
        "mfv    %1, S101\n"
        "mfv    %2, S102\n"
        : "=r"(eyeLX), "=r"(eyeLY), "=r"(eyeLZ)
        : "r"(mv.m)
    );
    if (vbo.compact16)
    {
        if (eyeLX < -2.0f || eyeLX > 18.0f ||
            eyeLY < -2.0f || eyeLY > 18.0f ||
            eyeLZ < -2.0f || eyeLZ > 18.0f)
            return false;
    }

    const unsigned char* base = static_cast<const unsigned char*>(vbo.data);
    const int iEyeX = static_cast<int>(eyeLX * 1024.0f);
    const int iEyeY = static_cast<int>(eyeLY * 1024.0f);
    const int iEyeZ = static_cast<int>(eyeLZ * 1024.0f);
    constexpr int kNearThresh = 2304; // 2.25 blocks in 1/1024 fixed-point section space

    // Exact byte offsets for non-compact GE vertices (must match vbo.vtype layout).
    int ncOff = 0;
    const int ncOffUv = ncOff;
    if (vbo.hasTexture) ncOff += 8;
    const int ncOffCol = ncOff;
    if (vbo.hasColor) ncOff += 4;
    if (vbo.hasNormals) ncOff += 12;
    const int ncOffPos = ncOff;

    bool mvpLoaded = false;
    bool hwMatrixApplied = false;
    bool nonCompactNeedsClip = false;
    if (s_clipOut.capacity() < 512)
        s_clipOut.reserve(512);
    s_clipOut.clear();

    auto loadMvpLazy = [&]() {
        if (!mvpLoaded)
        {
            const Mat4f mvp = matMul(s_projStack[s_projTop], mv);
            __asm__ volatile(
                "ulv.q C000.q,  0(%0)\n"
                "ulv.q C010.q, 16(%0)\n"
                "ulv.q C020.q, 32(%0)\n"
                "ulv.q C030.q, 48(%0)\n"
                :
                : "r"(mvp.m)
            );
            mvpLoaded = true;
        }
    };

    auto flushHwRun = [&](int runStart, int runVerts) {
        if (runVerts <= 0)
            return;
        const bool flushed = ensureListSpace(256);
        if (flushed || !hwMatrixApplied)
        {
            applyDrawState(vbo.hasTexture, vbo.hasColor, true);
            hwMatrixApplied = true;
        }
        const void* ptr = base + static_cast<std::size_t>(runStart) * static_cast<std::size_t>(vbo.stride);
        sceGuDrawArray(GU_TRIANGLES, vbo.vtype, runVerts, nullptr, ptr);
        ++s_pspDrawCount;
        s_pspVertexCount += static_cast<unsigned int>(runVerts);
    };

    for (int r = 0; r < rangeCount; ++r)
    {
        const int c = counts[r];
        if (c < 3)
            continue;
        const int first = firsts[r];
        const int end = first + c;
        int hwRunStart = first;
        int hwRunVerts = 0;

        for (int i = first; i + 2 < end; i += 3)
        {
            if (vbo.compact16)
            {
                const CompactTerrainVertex* cv0 = reinterpret_cast<const CompactTerrainVertex*>(base + static_cast<std::size_t>(i) * static_cast<std::size_t>(vbo.stride));
                const CompactTerrainVertex* cv1 = cv0 + 1;
                const CompactTerrainVertex* cv2 = cv0 + 2;
                const bool near0 = (std::abs(static_cast<int>(cv0->x) - iEyeX) <= kNearThresh &&
                                    std::abs(static_cast<int>(cv0->y) - iEyeY) <= kNearThresh &&
                                    std::abs(static_cast<int>(cv0->z) - iEyeZ) <= kNearThresh);
                const bool near1 = (!near0 &&
                                    std::abs(static_cast<int>(cv1->x) - iEyeX) <= kNearThresh &&
                                    std::abs(static_cast<int>(cv1->y) - iEyeY) <= kNearThresh &&
                                    std::abs(static_cast<int>(cv1->z) - iEyeZ) <= kNearThresh);
                const bool near2 = (!near0 && !near1 &&
                                    std::abs(static_cast<int>(cv2->x) - iEyeX) <= kNearThresh &&
                                    std::abs(static_cast<int>(cv2->y) - iEyeY) <= kNearThresh &&
                                    std::abs(static_cast<int>(cv2->z) - iEyeZ) <= kNearThresh);
                if (!near0 && !near1 && !near2)
                {
                    hwRunVerts += 3;
                    continue;
                }
            }

            loadMvpLazy();

            PspClipVert tri[3];
            for (int k = 0; k < 3; ++k)
            {
                const unsigned char* ptr = base + static_cast<std::size_t>(i + k) * static_cast<std::size_t>(vbo.stride);
                if (vbo.compact16)
                {
                    const CompactTerrainVertex* cv = reinterpret_cast<const CompactTerrainVertex*>(ptr);
                    tri[k].u = static_cast<float>(cv->u) * (1.0f / 32768.0f);
                    tri[k].v = static_cast<float>(cv->v) * (1.0f / 32768.0f);
                    tri[k].color = unpack565ToAbgr(cv->color565);
                    tri[k].x = static_cast<float>(cv->x) * (1.0f / 1024.0f);
                    tri[k].y = static_cast<float>(cv->y) * (1.0f / 1024.0f);
                    tri[k].z = static_cast<float>(cv->z) * (1.0f / 1024.0f);
                }
                else
                {
                    if (vbo.hasTexture)
                    {
                        std::memcpy(&tri[k].u, ptr + ncOffUv, 4);
                        std::memcpy(&tri[k].v, ptr + ncOffUv + 4, 4);
                    }
                    else
                    {
                        tri[k].u = 0.0f;
                        tri[k].v = 0.0f;
                    }
                    if (vbo.hasColor)
                        std::memcpy(&tri[k].color, ptr + ncOffCol, 4);
                    else
                        tri[k].color = s_currentColor;
                    std::memcpy(&tri[k].x, ptr + ncOffPos, 4);
                    std::memcpy(&tri[k].y, ptr + ncOffPos + 4, 4);
                    std::memcpy(&tri[k].z, ptr + ncOffPos + 8, 4);
                }
                alignas(16) float clip4[4];
                __asm__ volatile(
                    "mtv    %1, S100\n"
                    "mtv    %2, S101\n"
                    "mtv    %3, S102\n"
                    "vscl.q C110.q, C000.q, S100\n"
                    "vscl.q C120.q, C010.q, S101\n"
                    "vscl.q C130.q, C020.q, S102\n"
                    "vadd.q C110.q, C110.q, C120.q\n"
                    "vadd.q C110.q, C110.q, C130.q\n"
                    "vadd.q C110.q, C110.q, C030.q\n"
                    "usv.q   C110.q, 0(%0)\n"
                    :
                    : "r"(clip4), "r"(tri[k].x), "r"(tri[k].y), "r"(tri[k].z)
                    : "memory"
                );
                tri[k].cx = clip4[0];
                tri[k].cy = clip4[1];
                tri[k].cz = clip4[2];
                tri[k].cw = clip4[3];
            }

            // Trivial frustum reject.
            const bool rejected =
                (tri[0].cx < -tri[0].cw && tri[1].cx < -tri[1].cw && tri[2].cx < -tri[2].cw) ||
                (tri[0].cx >  tri[0].cw && tri[1].cx >  tri[1].cw && tri[2].cx >  tri[2].cw) ||
                (tri[0].cy < -tri[0].cw && tri[1].cy < -tri[1].cw && tri[2].cy < -tri[2].cw) ||
                (tri[0].cy >  tri[0].cw && tri[1].cy >  tri[1].cw && tri[2].cy >  tri[2].cw) ||
                (tri[0].cz < -tri[0].cw && tri[1].cz < -tri[1].cw && tri[2].cz < -tri[2].cw) ||
                (tri[0].cz >  tri[0].cw && tri[1].cz >  tri[1].cw && tri[2].cz >  tri[2].cw);
            if (rejected)
            {
                if (vbo.compact16)
                {
                    if (hwRunVerts > 0)
                    {
                        flushHwRun(hwRunStart, hwRunVerts);
                        hwRunVerts = 0;
                        mvpLoaded = false;
                    }
                    hwRunStart = i + 3;
                }
                else
                {
                    nonCompactNeedsClip = true;
                }
                continue;
            }

            // Trivial accept if all 3 vertices are safely inside PSP GE 12-bit guard band.
            bool safe = true;
            for (int k = 0; k < 3; ++k)
            {
                const float w = tri[k].cw;
                if (!(w > 0.0f && tri[k].cz >= -w && tri[k].cz <= w &&
                      std::fabs(tri[k].cx) <= 3.5f * w && std::fabs(tri[k].cy) <= 6.0f * w))
                {
                    safe = false;
                    break;
                }
            }
            if (safe)
            {
                if (vbo.compact16)
                {
                    // Keep unclipped nearby triangles in the exact same GU_VERTEX_16BIT HW run
                    // so real PSP GE 24-bit floats never diverge against GU_VERTEX_32BITF at block seams.
                    hwRunVerts += 3;
                    continue;
                }
                for (int k = 0; k < 3; ++k)
                    s_clipOut.push_back({ tri[k].u, tri[k].v, tri[k].color, tri[k].x, tri[k].y, tri[k].z });
                continue;
            }

            if (vbo.compact16)
            {
                if (hwRunVerts > 0)
                {
                    flushHwRun(hwRunStart, hwRunVerts);
                    hwRunVerts = 0;
                    mvpLoaded = false;
                }
                hwRunStart = i + 3;
            }
            else
            {
                nonCompactNeedsClip = true;
            }

            // Sutherland-Hodgman clip against near, left, right, bottom, top planes.
            PspClipVert bufA[10];
            PspClipVert bufB[10];
            bufA[0] = tri[0];
            bufA[1] = tri[1];
            bufA[2] = tri[2];
            int countIn = 3;
            PspClipVert* src = bufA;
            PspClipVert* dst = bufB;

            for (int plane = 0; plane < 5 && countIn >= 3; ++plane)
            {
                int countOut = 0;
                PspClipVert prev = src[countIn - 1];
                float prevD = pspClipPlaneDist(prev, plane);
                bool prevIn = (prevD >= 0.0f);
                for (int vi = 0; vi < countIn; ++vi)
                {
                    const PspClipVert& curr = src[vi];
                    const float currD = pspClipPlaneDist(curr, plane);
                    const bool currIn = (currD >= 0.0f);
                    if (currIn != prevIn)
                    {
                        const float denom = prevD - currD;
                        const float t = (std::fabs(denom) > 1e-7f) ? (prevD / denom) : 0.0f;
                        if (countOut < 10)
                            dst[countOut++] = pspLerpClipVert(prev, curr, t);
                    }
                    if (currIn && countOut < 10)
                        dst[countOut++] = curr;
                    prev = curr;
                    prevD = currD;
                    prevIn = currIn;
                }
                countIn = countOut;
                std::swap(src, dst);
            }

            for (int vi = 1; vi + 1 < countIn; ++vi)
            {
                s_clipOut.push_back({ src[0].u,      src[0].v,      src[0].color,      src[0].x,      src[0].y,      src[0].z });
                s_clipOut.push_back({ src[vi].u,     src[vi].v,     src[vi].color,     src[vi].x,     src[vi].y,     src[vi].z });
                s_clipOut.push_back({ src[vi + 1].u, src[vi + 1].v, src[vi + 1].color, src[vi + 1].x, src[vi + 1].y, src[vi + 1].z });
            }
        }

        if (vbo.compact16 && hwRunVerts > 0)
        {
            flushHwRun(hwRunStart, hwRunVerts);
            mvpLoaded = false;
        }
    }

    // For non-compact VBOs (e.g. ModelRenderer mob parts with normals), if every
    // triangle was safely inside the guard band, fall back to the direct HW VBO
    // draw so normals/lighting are preserved and zero vertices are copied.
    if (!vbo.compact16 && !nonCompactNeedsClip)
    {
        s_clipOut.clear();
        return false;
    }

    if (!s_clipOut.empty())
    {
        const int vtype = GU_TEXTURE_32BITF | GU_COLOR_8888 | GU_VERTEX_32BITF | GU_TRANSFORM_3D;
        const std::size_t totalVerts = s_clipOut.size();
        std::size_t off = 0;
        bool clipStateApplied = false;
        while (off < totalVerts)
        {
            const std::size_t chunkVerts = std::min<std::size_t>(1023u, totalVerts - off);
            const std::size_t bytes = chunkVerts * sizeof(PspClipOutVert);
            const std::size_t alignedBytes = (bytes + 15u) & ~static_cast<std::size_t>(15u);
            const bool flushed = ensureListSpace(static_cast<int>(alignedBytes) + 512);
            if (flushed || !clipStateApplied)
            {
                applyDrawState(vbo.hasTexture, vbo.hasColor, false);
                clipStateApplied = true;
            }
            void* geBuf = sceGuGetMemory(static_cast<int>(alignedBytes));
            if (!geBuf)
                break;
            std::memcpy(geBuf, &s_clipOut[off], bytes);
            sceGuDrawArray(GU_TRIANGLES, vtype, static_cast<int>(chunkVerts), nullptr, geBuf);
            ++s_pspDrawCount;
            s_pspVertexCount += static_cast<unsigned int>(chunkVerts);
            off += chunkVerts;
        }
    }
    if ((hwMatrixApplied || !s_clipOut.empty()) && vbo.hasColor)
        s_colorDirtyOnGu = true;
    return true;
}

bool renderDrawCapturedRanges(const RenderCapturedMesh& mesh, const int* firsts, const int* counts, int rangeCount)
{
    if (mesh.empty() || !firsts || !counts || rangeCount <= 0 || !s_guInitialized)
        return false;
    if (s_cullEnabled && s_cullAll)
        return true;

    if (mesh.pspVbo != 0 && mesh.pspVbo < s_staticVbos.size() && s_staticVbos[mesh.pspVbo].inUse)
    {
        const PspStaticVbo& vbo = s_staticVbos[mesh.pspVbo];
        ensureListActive();
        applyTextureIfNeeded(vbo.hasTexture);
        if (s_fogEnabled) applyFogIfNeeded();
        applyColorIfNeeded(vbo.hasColor);
        if (pspDrawNearSectionClipped(vbo, firsts, counts, rangeCount))
            return true;
        applyMatricesIfNeeded(vbo.compact16);

        const unsigned char* base = static_cast<const unsigned char*>(vbo.data);
        for (int i = 0; i < rangeCount; ++i)
        {
            const int c = counts[i];
            if (c <= 0)
                continue;
            const void* ptr = base + static_cast<std::size_t>(firsts[i]) * static_cast<std::size_t>(vbo.stride);
            if (ensureListSpace(256))
                applyDrawState(vbo.hasTexture, vbo.hasColor, vbo.compact16);
            sceGuDrawArray(vbo.guPrim, vbo.vtype, c, nullptr, ptr);
            ++s_pspDrawCount;
            s_pspVertexCount += static_cast<unsigned int>(c);
        }
        if (vbo.hasColor)
            s_colorDirtyOnGu = true;
        return true;
    }

    // Fallback when not yet uploaded as static VBO
    for (int i = 0; i < rangeCount; ++i)
    {
        if (counts[i] <= 0)
            continue;
        RenderInterleavedMesh view;
        view.data = mesh.raw.data();
        view.stride = mesh.stride;
        view.first = firsts[i];
        view.count = counts[i];
        view.primitive = mesh.primitive;
        view.positionShort = mesh.positionShort;
        view.positionOffset = mesh.positionOffset;
        view.hasTexture = mesh.hasTexture;
        view.texCoordOffset = mesh.texCoordOffset;
        view.hasColor = mesh.hasColor;
        view.colorOffset = mesh.colorOffset;
        view.hasNormals = mesh.hasNormals;
        view.normalOffset = mesh.normalOffset;
        view.hasBrightness = mesh.hasBrightness;
        view.brightnessOffset = mesh.brightnessOffset;
        renderDrawInterleaved(view);
    }
    return true;
}

bool renderDrawCaptured(const RenderCapturedMesh& mesh)
{
    if (mesh.empty() || !s_guInitialized)
        return false;
    if (s_cullEnabled && s_cullAll)
        return true;

    if (mesh.pspVbo != 0 && mesh.pspVbo < s_staticVbos.size() && s_staticVbos[mesh.pspVbo].inUse)
    {
        const PspStaticVbo& vbo = s_staticVbos[mesh.pspVbo];
        ensureListActive();
        applyTextureIfNeeded(vbo.hasTexture);
        if (s_fogEnabled) applyFogIfNeeded();
        applyColorIfNeeded(vbo.hasColor);
        {
            const int f0 = 0;
            const int c0 = vbo.vertexCount;
            if (pspDrawNearSectionClipped(vbo, &f0, &c0, 1))
                return true;
        }
        applyMatricesIfNeeded(vbo.compact16);
        if (ensureListSpace(256))
            applyDrawState(vbo.hasTexture, vbo.hasColor, vbo.compact16);
        sceGuDrawArray(vbo.guPrim, vbo.vtype, vbo.vertexCount, nullptr, vbo.data);
        ++s_pspDrawCount;
        s_pspVertexCount += static_cast<unsigned int>(vbo.vertexCount);
        if (vbo.hasColor)
            s_colorDirtyOnGu = true;
        return true;
    }

    RenderInterleavedMesh view;
    view.data = mesh.raw.data();
    view.stride = mesh.stride;
    view.first = 0;
    view.count = mesh.vertexCount;
    view.primitive = mesh.primitive;
    view.positionShort = mesh.positionShort;
    view.positionOffset = mesh.positionOffset;
    view.hasTexture = mesh.hasTexture;
    view.texCoordOffset = mesh.texCoordOffset;
    view.hasColor = mesh.hasColor;
    view.colorOffset = mesh.colorOffset;
    view.hasNormals = mesh.hasNormals;
    view.normalOffset = mesh.normalOffset;
    view.hasBrightness = mesh.hasBrightness;
    view.brightnessOffset = mesh.brightnessOffset;
    return renderDrawInterleaved(view);
}

bool renderDrawInterleaved(const RenderInterleavedMesh& mesh)
{
    if (mesh.data == nullptr || mesh.stride <= 0 || mesh.count <= 0)
        return false;

    if (s_pspCurrentRecordingList > 0)
    {
        if (static_cast<std::size_t>(s_pspCurrentRecordingList) >= s_pspLists.size())
            s_pspLists.resize(s_pspCurrentRecordingList + 1);
        RenderCapturedMesh captured;
        if (!renderCaptureInterleaved(mesh, captured, false))
            return false;
        const std::uint32_t meshIdx = static_cast<std::uint32_t>(s_pspLists[s_pspCurrentRecordingList].meshes.size());
        s_pspLists[s_pspCurrentRecordingList].meshes.push_back(std::move(captured));
        PspDisplayCmd cmd;
        cmd.type = PspDisplayCmdType::DrawCaptured;
        cmd.data.meshIndex = meshIdx;
        s_pspLists[s_pspCurrentRecordingList].commands.push_back(cmd);
        return true;
    }

    if (!s_guInitialized)
        return false;
    if (s_cullEnabled && s_cullAll)
        return true;

    bool expandQuads = false;
    bool closeLoop = false;
    const int guPrim = primitiveToGu(mesh.primitive, expandQuads, closeLoop);

    const bool bakePerVertexBrightness = mesh.hasBrightness && s_lightmapValid;
    const bool applyCurrentLmToVerts = !bakePerVertexBrightness && mesh.hasColor && s_lightmapEnabled && s_lightmapValid;
    const bool effectiveHasColor = mesh.hasColor || bakePerVertexBrightness;

    int vtype = 0, outStride = 0, offCol = 0, offNorm = 0, offPos = 0;
    computeFloatGeLayout(mesh.hasTexture, effectiveHasColor, mesh.hasNormals,
                         vtype, outStride, offCol, offNorm, offPos);

    const unsigned char* srcBase = static_cast<const unsigned char*>(mesh.data) +
                                   static_cast<std::size_t>(mesh.first) * static_cast<std::size_t>(mesh.stride);

    ensureListActive();
    applyTextureIfNeeded(mesh.hasTexture);
    if (s_fogEnabled) applyFogIfNeeded();
    applyMatricesIfNeeded(false);
    applyColorIfNeeded(effectiveHasColor);

    if ((guPrim == GU_LINES || guPrim == GU_LINE_STRIP) && !closeLoop &&
        !mesh.hasTexture && !mesh.hasNormals && !mesh.positionShort && mesh.count >= 2 && mesh.count <= 256)
    {
        // Reject line segments behind the near plane or outside GE's 12-bit guard band
        // so standing right inside tall grass / thin blocks can never hang real PSP GE hardware.
        const Mat4f mvp = matMul(s_projStack[s_projTop], s_mvStack[s_mvTop]);
        auto isVertSafe = [&](const float* p) -> bool {
            const float x = p[0], y = p[1], z = p[2];
            const float cx = mvp.m[0]*x + mvp.m[4]*y + mvp.m[8]*z  + mvp.m[12];
            const float cy = mvp.m[1]*x + mvp.m[5]*y + mvp.m[9]*z  + mvp.m[13];
            const float cw = mvp.m[3]*x + mvp.m[7]*y + mvp.m[11]*z + mvp.m[15];
            return (cw > 0.05f && std::fabs(cx) <= 4.0f * cw && std::fabs(cy) <= 4.0f * cw);
        };
        const int segCount = (guPrim == GU_LINE_STRIP) ? (mesh.count - 1) : (mesh.count / 2);
        const int maxOutBytes = segCount * 2 * outStride;
        if (segCount > 0 && ensureListSpace(maxOutBytes + 512))
            applyDrawState(false, mesh.hasColor, false);
        unsigned char* dst = (segCount > 0) ? static_cast<unsigned char*>(allocGeMemAligned16(maxOutBytes)) : nullptr;
        int outVerts = 0;
        if (dst)
        {
            for (int s = 0; s < segCount; ++s)
            {
                const int i0 = (guPrim == GU_LINE_STRIP) ? s : (s * 2);
                const int i1 = (guPrim == GU_LINE_STRIP) ? (s + 1) : (s * 2 + 1);
                const unsigned char* v0 = srcBase + static_cast<std::size_t>(i0) * static_cast<std::size_t>(mesh.stride);
                const unsigned char* v1 = srcBase + static_cast<std::size_t>(i1) * static_cast<std::size_t>(mesh.stride);
                const float* p0 = reinterpret_cast<const float*>(v0 + mesh.positionOffset);
                const float* p1 = reinterpret_cast<const float*>(v1 + mesh.positionOffset);
                if (!isVertSafe(p0) || !isVertSafe(p1))
                    continue;
                writeFloatGeVertex(dst + static_cast<std::size_t>(outVerts + 0) * outStride, v0,
                                   false, mesh.positionOffset, false, 0,
                                   mesh.hasColor, mesh.colorOffset, false, 0, offCol, offNorm, offPos);
                writeFloatGeVertex(dst + static_cast<std::size_t>(outVerts + 1) * outStride, v1,
                                   false, mesh.positionOffset, false, 0,
                                   mesh.hasColor, mesh.colorOffset, false, 0, offCol, offNorm, offPos);
                outVerts += 2;
            }
            if (outVerts >= 2)
            {
                sceGuDrawArray(GU_LINES, vtype, outVerts, nullptr, dst);
                ++s_pspDrawCount;
                s_pspVertexCount += static_cast<unsigned int>(outVerts);
            }
        }
        if (mesh.hasColor)
            s_colorDirtyOnGu = true;
        return true;
    }

    static std::vector<unsigned char> s_interleavedScratch;
    if (expandQuads)
    {
        static const int kQuadIdx[6] = {0, 1, 2, 0, 2, 3};
        const int totalQuads = mesh.count / 4;
        const int maxQuadsPerBatch = 1024;
        int doneQuads = 0;
        while (doneQuads < totalQuads)
        {
            const int batchQuads = std::min(maxQuadsPerBatch, totalQuads - doneQuads);
            const int outVerts = batchQuads * 6;
            const int outBytes = outVerts * outStride;
            if (ensureListSpace(outBytes + 512))
                applyDrawState(mesh.hasTexture, effectiveHasColor, false);
            unsigned char* dst = static_cast<unsigned char*>(allocGeMemAligned16(outBytes));
            if (!dst)
                break;
            if (s_interleavedScratch.size() < static_cast<std::size_t>(outBytes))
                s_interleavedScratch.resize(static_cast<std::size_t>(outBytes));
            unsigned char* scratch = s_interleavedScratch.data();
            for (int q = 0; q < batchQuads; ++q)
            {
                const int sq = doneQuads + q;
                for (int k = 0; k < 6; ++k)
                {
                    const int si = sq * 4 + kQuadIdx[k];
                    const int di = q * 6 + k;
                    writeFloatGeVertex(scratch + static_cast<std::size_t>(di) * outStride,
                                       srcBase + static_cast<std::size_t>(si) * mesh.stride,
                                       mesh.positionShort, mesh.positionOffset,
                                       mesh.hasTexture, mesh.texCoordOffset,
                                       mesh.hasColor, mesh.colorOffset,
                                       mesh.hasNormals, mesh.normalOffset,
                                       offCol, offNorm, offPos,
                                       bakePerVertexBrightness, mesh.brightnessOffset,
                                       applyCurrentLmToVerts);
                }
            }
            std::memcpy(dst, scratch, static_cast<std::size_t>(outBytes));
            sceGuDrawArray(GU_TRIANGLES, vtype, outVerts, nullptr, dst);
            ++s_pspDrawCount;
            s_pspVertexCount += static_cast<unsigned int>(outVerts);
            doneQuads += batchQuads;
        }
    }
    else if (closeLoop)
    {
        const int outVerts = mesh.count + 1;
        const int outBytes = outVerts * outStride;
        if (ensureListSpace(outBytes + 512))
            applyDrawState(mesh.hasTexture, mesh.hasColor, false);
        unsigned char* dst = static_cast<unsigned char*>(allocGeMemAligned16(outBytes));
        if (dst)
        {
            if (s_interleavedScratch.size() < static_cast<std::size_t>(outBytes))
                s_interleavedScratch.resize(static_cast<std::size_t>(outBytes));
            unsigned char* scratch = s_interleavedScratch.data();
            for (int i = 0; i < mesh.count; ++i)
            {
                writeFloatGeVertex(scratch + static_cast<std::size_t>(i) * outStride,
                                   srcBase + static_cast<std::size_t>(i) * mesh.stride,
                                   mesh.positionShort, mesh.positionOffset,
                                   mesh.hasTexture, mesh.texCoordOffset,
                                   mesh.hasColor, mesh.colorOffset,
                                   mesh.hasNormals, mesh.normalOffset,
                                   offCol, offNorm, offPos);
            }
            std::memcpy(scratch + static_cast<std::size_t>(mesh.count) * outStride, scratch, static_cast<std::size_t>(outStride));
            std::memcpy(dst, scratch, static_cast<std::size_t>(outBytes));
            sceGuDrawArray(GU_LINE_STRIP, vtype, outVerts, nullptr, dst);
            ++s_pspDrawCount;
            s_pspVertexCount += static_cast<unsigned int>(outVerts);
        }
    }
    else
    {
        int batchLimit = 3000;
        if (guPrim == GU_TRIANGLES) batchLimit = 3000;
        else if (guPrim == GU_LINES) batchLimit = 3000;
        else if (guPrim == GU_TRIANGLE_STRIP || guPrim == GU_TRIANGLE_FAN || guPrim == GU_LINE_STRIP)
            batchLimit = mesh.count; // Keep connected primitives intact (clamp below if huge)

        if (batchLimit * outStride > (kGeListBytes / 2))
            batchLimit = ((kGeListBytes / 2) / outStride);

        int offset = 0;
        while (offset < mesh.count)
        {
            const int n = std::min(batchLimit, mesh.count - offset);
            const int outBytes = n * outStride;
            if (ensureListSpace(outBytes + 512))
                applyDrawState(mesh.hasTexture, effectiveHasColor, false);
            unsigned char* dst = static_cast<unsigned char*>(allocGeMemAligned16(outBytes));
            if (!dst)
                break;
            if (s_interleavedScratch.size() < static_cast<std::size_t>(outBytes))
                s_interleavedScratch.resize(static_cast<std::size_t>(outBytes));
            unsigned char* scratch = s_interleavedScratch.data();
            for (int i = 0; i < n; ++i)
            {
                writeFloatGeVertex(scratch + static_cast<std::size_t>(i) * outStride,
                                   srcBase + static_cast<std::size_t>(offset + i) * mesh.stride,
                                   mesh.positionShort, mesh.positionOffset,
                                   mesh.hasTexture, mesh.texCoordOffset,
                                   mesh.hasColor, mesh.colorOffset,
                                   mesh.hasNormals, mesh.normalOffset,
                                   offCol, offNorm, offPos,
                                   bakePerVertexBrightness, mesh.brightnessOffset,
                                   applyCurrentLmToVerts);
            }
            std::memcpy(dst, scratch, static_cast<std::size_t>(outBytes));
            sceGuDrawArray(guPrim, vtype, n, nullptr, dst);
            ++s_pspDrawCount;
            s_pspVertexCount += static_cast<unsigned int>(n);
            offset += n;
        }
    }

    if (effectiveHasColor)
        s_colorDirtyOnGu = true;
    return true;
}

// ── Emulated display lists ──
int renderGenerateDisplayLists(int count)
{
    if (count <= 0)
        return 0;
    if (s_pspLists.empty())
        s_pspLists.resize(1);
    int run = 0;
    int runStart = 0;
    for (std::size_t i = 1; i < s_pspLists.size(); ++i)
    {
        if (!s_pspLists[i].inUse)
        {
            if (run == 0) runStart = static_cast<int>(i);
            ++run;
            if (run == count)
            {
                for (int j = 0; j < count; ++j)
                {
                    s_pspLists[runStart + j].clear();
                    s_pspLists[runStart + j].inUse = true;
                }
                return runStart;
            }
        }
        else
        {
            run = 0;
        }
    }
    const int base = static_cast<int>(s_pspLists.size());
    s_pspLists.resize(base + count);
    for (int j = 0; j < count; ++j)
    {
        s_pspLists[base + j].clear();
        s_pspLists[base + j].inUse = true;
    }
    return base;
}

void renderDeleteDisplayLists(int first, int count)
{
    if (first <= 0 || count <= 0)
        return;
    int end = first + count;
    if (static_cast<std::size_t>(end) > s_pspLists.size())
        end = static_cast<int>(s_pspLists.size());
    for (int i = first; i < end; ++i)
        s_pspLists[i].clear();
}

void renderBeginDisplayList(int list)
{
    if (list <= 0)
        return;
    if (static_cast<std::size_t>(list) >= s_pspLists.size())
        s_pspLists.resize(list + 1);
    s_pspLists[list].clear();
    s_pspLists[list].inUse = true;
    s_pspCurrentRecordingList = list;
}

void renderEndDisplayList()
{
    if (s_pspCurrentRecordingList > 0 &&
        static_cast<std::size_t>(s_pspCurrentRecordingList) < s_pspLists.size())
    {
        PspDisplayList& dl = s_pspLists[s_pspCurrentRecordingList];
        for (auto& m : dl.meshes)
            renderUploadCapturedVbo(m);
    }
    s_pspCurrentRecordingList = 0;
}

int renderGetDisplayListTexture(int list)
{
    if (list <= 0 || static_cast<std::size_t>(list) >= s_pspLists.size())
        return 0;
    PspDisplayList& dl = s_pspLists[list];
    if (!dl.texCacheValid)
    {
        dl.texCache = 0;
        for (const PspDisplayCmd& cmd : dl.commands)
        {
            if (cmd.type == PspDisplayCmdType::BindTexture)
            {
                dl.texCache = cmd.data.integer;
                break;
            }
        }
        dl.texCacheValid = true;
    }
    return dl.texCache;
}

void renderCallDisplayList(int list)
{
    if (list <= 0 || static_cast<std::size_t>(list) >= s_pspLists.size())
        return;

    if (s_pspCurrentRecordingList > 0)
    {
        PspDisplayCmd cmd;
        cmd.type = PspDisplayCmdType::CallList;
        cmd.data.integer = list;
        s_pspLists[s_pspCurrentRecordingList].commands.push_back(cmd);
        return;
    }

    const PspDisplayList& dl = s_pspLists[list];
    if (!dl.inUse)
        return;

    for (const PspDisplayCmd& cmd : dl.commands)
    {
        switch (cmd.type)
        {
            case PspDisplayCmdType::DrawCaptured:
                if (cmd.data.meshIndex < dl.meshes.size())
                    renderDrawCaptured(dl.meshes[cmd.data.meshIndex]);
                break;
            case PspDisplayCmdType::PushMatrix:
                renderPushMatrix();
                break;
            case PspDisplayCmdType::PopMatrix:
                renderPopMatrix();
                break;
            case PspDisplayCmdType::Translate:
                renderTranslate(cmd.data.translate.x, cmd.data.translate.y, cmd.data.translate.z);
                break;
            case PspDisplayCmdType::Scale:
                renderScale(cmd.data.scale.x, cmd.data.scale.y, cmd.data.scale.z);
                break;
            case PspDisplayCmdType::Rotate:
                renderRotate(cmd.data.rotate.angle, cmd.data.rotate.x, cmd.data.rotate.y, cmd.data.rotate.z);
                break;
            case PspDisplayCmdType::Color4f:
                renderColor4f(cmd.data.color.r, cmd.data.color.g, cmd.data.color.b, cmd.data.color.a);
                break;
            case PspDisplayCmdType::BindTexture:
                renderBindTexture(cmd.data.integer);
                break;
            case PspDisplayCmdType::CallList:
                renderCallDisplayList(cmd.data.integer);
                break;
        }
    }
}

void renderCallDisplayLists(int count, const int* lists)
{
    if (!lists || count <= 0)
        return;
    for (int i = 0; i < count; ++i)
        renderCallDisplayList(lists[i]);
}

#if PLATFORM_MODEL_PERSISTENT_MESH
int renderCreatePersistentMesh()
{
    if (s_persistentMeshes.empty())
        s_persistentMeshes.resize(1); // 0 is invalid
    for (std::size_t i = 1; i < s_persistentMeshes.size(); ++i)
    {
        if (!s_persistentMeshes[i].inUse)
        {
            s_persistentMeshes[i] = PspPersistentMeshSlot{};
            s_persistentMeshes[i].inUse = true;
            return static_cast<int>(i);
        }
    }
    const int handle = static_cast<int>(s_persistentMeshes.size());
    PspPersistentMeshSlot slot;
    slot.inUse = true;
    s_persistentMeshes.push_back(slot);
    return handle;
}

void renderDestroyPersistentMesh(int handle)
{
    if (handle <= 0 || static_cast<std::size_t>(handle) >= s_persistentMeshes.size())
        return;
    PspPersistentMeshSlot& slot = s_persistentMeshes[static_cast<std::size_t>(handle)];
    if (slot.vboId != 0 && slot.vboId < s_staticVbos.size() && s_staticVbos[slot.vboId].inUse)
    {
        if (s_staticVbos[slot.vboId].data)
            scheduleFreeVbo(s_staticVbos[slot.vboId].data, s_staticVbos[slot.vboId].byteSize);
        s_staticVbos[slot.vboId] = PspStaticVbo{};
    }
    slot = PspPersistentMeshSlot{};
}

bool renderCompilePersistentMesh(int handle, const RenderInterleavedMesh& mesh)
{
    if (handle <= 0 || static_cast<std::size_t>(handle) >= s_persistentMeshes.size())
        return false;
    PspPersistentMeshSlot& slot = s_persistentMeshes[static_cast<std::size_t>(handle)];
    if (!slot.inUse || mesh.data == nullptr || mesh.stride <= 0 || mesh.count <= 0)
        return false;

    if (slot.vboId != 0 && slot.vboId < s_staticVbos.size() && s_staticVbos[slot.vboId].inUse)
    {
        if (s_staticVbos[slot.vboId].data)
            scheduleFreeVbo(s_staticVbos[slot.vboId].data, s_staticVbos[slot.vboId].byteSize);
        s_staticVbos[slot.vboId] = PspStaticVbo{};
    }
    slot.vboId = 0;

    bool expandQuads = false;
    bool closeLoop = false;
    const int guPrim = primitiveToGu(mesh.primitive, expandQuads, closeLoop);

    int outCount = mesh.count;
    if (expandQuads)
        outCount = (mesh.count / 4) * 6;
    else if (closeLoop && mesh.count >= 2)
        outCount = mesh.count + 1;
    if (outCount <= 0)
        return false;

    // Always use the float GE layout for persistent model meshes so normals,
    // live lighting/hurt tint, and arbitrary scales are preserved (never compact16).
    int vtype = 0, outStride = 0, offCol = 0, offNorm = 0, offPos = 0;
    computeFloatGeLayout(mesh.hasTexture, mesh.hasColor, mesh.hasNormals,
                         vtype, outStride, offCol, offNorm, offPos);

    const std::size_t byteSize = static_cast<std::size_t>(outCount) * static_cast<std::size_t>(outStride);
    unsigned char* dst = static_cast<unsigned char*>(vboAlloc(byteSize));
    if (!dst)
        return false;

    const unsigned char* srcBase = static_cast<const unsigned char*>(mesh.data) +
                                   static_cast<std::size_t>(mesh.first) * static_cast<std::size_t>(mesh.stride);

    if (expandQuads)
    {
        static const int kQuadIdx[6] = {0, 1, 2, 0, 2, 3};
        const int quadCount = mesh.count / 4;
        for (int q = 0; q < quadCount; ++q)
        {
            for (int k = 0; k < 6; ++k)
            {
                const int si = q * 4 + kQuadIdx[k];
                const int di = q * 6 + k;
                writeFloatGeVertex(dst + static_cast<std::size_t>(di) * outStride,
                                   srcBase + static_cast<std::size_t>(si) * mesh.stride,
                                   mesh.positionShort, mesh.positionOffset,
                                   mesh.hasTexture, mesh.texCoordOffset,
                                   mesh.hasColor, mesh.colorOffset,
                                   mesh.hasNormals, mesh.normalOffset,
                                   offCol, offNorm, offPos);
            }
        }
    }
    else
    {
        for (int i = 0; i < mesh.count; ++i)
        {
            writeFloatGeVertex(dst + static_cast<std::size_t>(i) * outStride,
                               srcBase + static_cast<std::size_t>(i) * mesh.stride,
                               mesh.positionShort, mesh.positionOffset,
                               mesh.hasTexture, mesh.texCoordOffset,
                               mesh.hasColor, mesh.colorOffset,
                               mesh.hasNormals, mesh.normalOffset,
                               offCol, offNorm, offPos);
        }
        if (closeLoop && mesh.count >= 2)
        {
            std::memcpy(dst + static_cast<std::size_t>(mesh.count) * outStride, dst, static_cast<std::size_t>(outStride));
        }
    }

    sceKernelDcacheWritebackRange(dst, static_cast<unsigned int>(byteSize));

    const unsigned int id = allocStaticVboSlot();
    PspStaticVbo& vbo = s_staticVbos[id];
    vbo.data = dst;
    vbo.byteSize = byteSize;
    vbo.vertexCount = outCount;
    vbo.stride = outStride;
    vbo.vtype = vtype;
    vbo.guPrim = guPrim;
    vbo.compact16 = false;
    vbo.hasTexture = mesh.hasTexture;
    vbo.hasColor = mesh.hasColor;
    vbo.hasNormals = mesh.hasNormals;
    slot.vboId = id;
    return true;
}

bool renderDrawPersistentMesh(int handle)
{
    if (!s_guInitialized || s_pspCurrentRecordingList > 0)
        return false;
    if (s_cullEnabled && s_cullAll)
        return true;
    if (handle <= 0 || static_cast<std::size_t>(handle) >= s_persistentMeshes.size())
        return false;
    const PspPersistentMeshSlot& slot = s_persistentMeshes[static_cast<std::size_t>(handle)];
    if (!slot.inUse || slot.vboId == 0 || slot.vboId >= s_staticVbos.size())
        return false;
    const PspStaticVbo& vbo = s_staticVbos[slot.vboId];
    if (!vbo.inUse || !vbo.data || vbo.vertexCount <= 0)
        return false;

    ensureListActive();
    applyDrawState(vbo.hasTexture, vbo.hasColor, false);
    if (ensureListSpace(256))
        applyDrawState(vbo.hasTexture, vbo.hasColor, false);
    sceGuDrawArray(vbo.guPrim, vbo.vtype, vbo.vertexCount, nullptr, vbo.data);
    ++s_pspDrawCount;
    s_pspVertexCount += static_cast<unsigned int>(vbo.vertexCount);
    if (vbo.hasColor)
        s_colorDirtyOnGu = true;
    return true;
}
#endif // PLATFORM_MODEL_PERSISTENT_MESH

#endif // PLATFORM_PSP
