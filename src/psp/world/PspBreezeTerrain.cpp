#include "platform/PlatformConfig.h"

#if PLATFORM_PSP
#include "psp/world/PspBreezeTerrain.h"
#include "psp/world/DsiBreeze.h"
#include "psp/system/PspMeOffload.h"
#include "net/minecraft/src/BiomeGenBase.h"
#include "net/minecraft/src/Block.h"
#include "net/minecraft/src/BlockGrass.h"

#include <cstdint>
#include <cstring>

namespace
{
using Word = std::uint32_t;

// Biomes whose shore is sand: ocean, plains, desert, hills, forest and jungle.
constexpr std::uint32_t kSandShore = 0x20001Fu;
constexpr std::uint32_t kShoreFlag = 1u << 24;
constexpr std::uint32_t kColdFlag  = 1u << 25;

constexpr std::uint8_t kBedrockRows[16] = {0, 3, 5, 7, 0, 3, 3, 7, 2, 1, 5, 3, 4, 7, 1, 3};

// Fast portable word-aligned column fill replacing ARM DsiBreezeKernel.s.
void pspBreezeFill(std::uint32_t *blocks, const std::uint8_t *heights,
                   std::uint32_t stone, std::uint32_t water)
{
    constexpr std::uint32_t kWaterWords = 63u / 4u; // y = 0..59 (words 0..14), plus partial word 15 (60..62)
    constexpr std::uint32_t kColWords   = 128u / 4u;
    const std::uint32_t waterMaskTop = 0x00FFFFFFu; // bytes 0,1,2 -> y=60,61,62

    for (int col = 0; col < 256; ++col)
    {
        std::uint32_t *dst = blocks + col * kColWords;
        const std::uint32_t h = heights[col]; // 1..120
        const std::uint32_t fullStone = h >> 2;
        const std::uint32_t remStone  = h & 3u;

        std::uint32_t w = 0;
        for (; w < fullStone; ++w)
            dst[w] = stone;

        if (remStone != 0)
        {
            const std::uint32_t sMask = (1u << (remStone * 8u)) - 1u;
            std::uint32_t val = stone & sMask;
            if (w < kWaterWords)
                val |= water & ~sMask;
            else if (w == kWaterWords)
                val |= (water & waterMaskTop) & ~sMask;
            dst[w++] = val;
        }

        for (; w < kWaterWords; ++w)
            dst[w] = water;

        if (w == kWaterWords)
            dst[w++] = water & waterMaskTop;

        for (; w < kColWords; ++w)
            dst[w] = 0u;
    }
}
} // namespace

// Pure integer kernel — safe to execute on either PSP Media Engine (ME) or main CPU (SC).
// Uses zero heap allocations, zero VFPU, zero syscalls, and zero external pointers.
extern "C" void pspMeBreezeChunkKernel(const PspMeBreezeJob *job,
                                       std::uint8_t *outBlocks,
                                       std::uint8_t *outBiomes,
                                       std::uint8_t *outColTop)
{
    DsiBreeze::Keys keys{};
    keys.continent[0] = job->continent[0];
    keys.continent[1] = job->continent[1];
    keys.temperature[0] = job->temperature[0];
    keys.temperature[1] = job->temperature[1];
    keys.humidity[0] = job->humidity[0];
    keys.humidity[1] = job->humidity[1];
    keys.height[0] = job->height[0];
    keys.height[1] = job->height[1];
    keys.height[2] = job->height[2];
    keys.height[3] = job->height[3];
    keys.column = job->column;

    DsiBreeze::ChunkPlan plan;
    DsiBreeze::planChunk(keys, job->chunkX, job->chunkZ, plan);

    const std::uint8_t sandId      = job->sandId;
    const std::uint8_t sandstoneId = job->sandstoneId;
    const std::uint8_t iceId       = job->iceId;
    const Word stone   = static_cast<Word>(job->stoneId) * 0x01010101u;
    const Word water   = static_cast<Word>(job->waterId) * 0x01010101u;
    const Word bedrock = static_cast<Word>(job->bedrockId) * 0x01010101u;
    const std::uint8_t bedrockId = job->bedrockId;

    std::uint32_t surface[5][8];
    for (int a = 0; a < 5; ++a)
    {
        for (int b = 0; b < 5; ++b)
        {
            const std::uint32_t id = plan.lattice[a][b] & 31u;
            surface[a][b] = id
                | (static_cast<std::uint32_t>(job->biomeTop[id]) << 8)
                | (static_cast<std::uint32_t>(job->biomeFiller[id]) << 16)
                | ((((kSandShore >> id) & 1u) != 0) ? kShoreFlag : 0u)
                | (DsiBreeze::cold(id) ? kColdFlag : 0u);
        }
    }

    alignas(4) std::uint8_t heights[256];
    std::uint8_t shape[256];
    for (int a = 0; a < 5; ++a)
        for (int b = 0; b < 5; ++b)
            plan.detail[a][b] *= 85;

    for (int x = 0; x < 16; ++x)
    {
        const int a = x >> 2, fx = x & 3;
        std::int32_t row[5], fine[5];
        for (int b = 0; b < 5; ++b)
        {
            row[b]  = plan.height[a][b] * (4 - fx) + plan.height[a + 1][b] * fx;
            fine[b] = plan.detail[a][b] * (4 - fx) + plan.detail[a + 1][b] * fx;
        }
        std::uint8_t *height = heights + x * 16;
        std::uint8_t *columnShape = shape + x * 16;
        std::uint8_t *colTop = outColTop + x * 16;
        for (int b = 0; b < 4; ++b)
        {
            std::int32_t at = row[b] * 4, noise = fine[b] * 4;
            const std::int32_t step = row[b + 1] - row[b];
            const std::int32_t noiseStep = fine[b + 1] - fine[b];
            for (int fz = 0; fz < 4; ++fz, at += step, noise += noiseStep)
            {
                const std::uint32_t h = static_cast<std::uint32_t>(at) >> 20;
                *height++ = static_cast<std::uint8_t>(h);
                *colTop++ = static_cast<std::uint8_t>(h < 62u ? 62u : h);
                *columnShape++ = static_cast<std::uint8_t>(((noise + 0xC00000) >> 18) | (noise > -1536 * 85 * 16 ? 0x80 : 0));
            }
        }
    }

    pspBreezeFill(reinterpret_cast<std::uint32_t *>(outBlocks), heights, stone, water);

    std::uint32_t hashZ[16];
    for (int z = 0; z < 16; ++z)
        hashZ[z] = static_cast<std::uint32_t>(job->chunkZ * 16 + z) * 0x85EBCA77u;

    Word bedrockWords[16];
    for (int i = 0; i < 16; ++i)
    {
        const std::uint32_t rows = (static_cast<std::uint32_t>(kBedrockRows[i]) << 1) | 1u;
        Word mask = 0;
        for (int y = 0; y < 4; ++y)
            if ((rows >> y) & 1u)
                mask |= 0xFFu << (8 * y);
        bedrockWords[i] = stone ^ (mask & (stone ^ bedrock));
    }

    std::uint8_t *bytes = outBlocks;
    const std::uint8_t *height = heights;
    const std::uint8_t *columnShape = shape;
    for (int x = 0; x < 16; ++x)
    {
        const std::uint32_t hashX = (static_cast<std::uint32_t>(job->chunkX * 16 + x) * 0x9E3779B1u) ^ keys.column;
        std::uint8_t *ids = outBiomes + x;
        for (int z = 0; z < 16; ++z, bytes += 128, ids += 16)
        {
            const int h = *height++;
            const std::uint32_t form = *columnShape++;
            std::uint32_t bits = hashX ^ hashZ[z];
            bits ^= bits >> 15;
            bits *= 0x2C1B3C6Du;
            bits ^= bits >> 13;
            const std::uint32_t at = surface[DsiBreeze::pickX(bits, x)][DsiBreeze::pickZ(bits, z)];
            *ids = static_cast<std::uint8_t>(at);

            std::uint32_t top = at >> 8;
            std::uint32_t filler = at >> 16;
            if (static_cast<std::uint32_t>(h - 59) <= 4u && (at & kShoreFlag) != 0 && (form & 0x80u) != 0)
                top = filler = sandId;
            bytes[h] = static_cast<std::uint8_t>(h < 62 ? filler : top);

            int depth = static_cast<int>(((form & 0x7Fu) + ((bits >> 24) & 15u)) >> 4);
            if (depth > h - 1)
                depth = h - 1;
            std::uint8_t *const under = bytes + h;
            switch (depth)
            {
            case 5: under[-5] = static_cast<std::uint8_t>(filler); [[fallthrough]];
            case 4: under[-4] = static_cast<std::uint8_t>(filler); [[fallthrough]];
            case 3: under[-3] = static_cast<std::uint8_t>(filler); [[fallthrough]];
            case 2: under[-2] = static_cast<std::uint8_t>(filler); [[fallthrough]];
            case 1: under[-1] = static_cast<std::uint8_t>(filler); [[fallthrough]];
            default: break;
            }
            if (static_cast<std::uint8_t>(filler) == sandId)
            {
                for (int y = h - depth - 1, extra = static_cast<int>((bits >> 14) & 3u); y > 0 && extra-- > 0; --y)
                    bytes[y] = sandstoneId;
            }
            if (h < 62 && (at & kColdFlag) != 0)
                bytes[62] = iceId;

            *reinterpret_cast<Word *>(bytes) = bedrockWords[bits & 15u];
            if ((bits & 0xF0u) < 0x30u)
                bytes[4] = bedrockId;
        }
    }
}

void pspBreezeTerrain(int64_t seed, int_t chunkX, int_t chunkZ,
                      byte_t *blocks, byte_t biomeIds[256], byte_t columnTop[256])
{
    static int64_t s_cachedSeed = 0;
    static bool s_hasCachedKeys = false;
    static DsiBreeze::Keys s_cachedKeys{};
    if (!s_hasCachedKeys || s_cachedSeed != seed)
    {
        s_cachedSeed = seed;
        s_cachedKeys = DsiBreeze::keysFromSeed(seed);
        s_hasCachedKeys = true;
    }

    PspMeBreezeJob job{};
    job.continent[0] = s_cachedKeys.continent[0];
    job.continent[1] = s_cachedKeys.continent[1];
    job.temperature[0] = s_cachedKeys.temperature[0];
    job.temperature[1] = s_cachedKeys.temperature[1];
    job.humidity[0] = s_cachedKeys.humidity[0];
    job.humidity[1] = s_cachedKeys.humidity[1];
    job.height[0] = s_cachedKeys.height[0];
    job.height[1] = s_cachedKeys.height[1];
    job.height[2] = s_cachedKeys.height[2];
    job.height[3] = s_cachedKeys.height[3];
    job.column = s_cachedKeys.column;
    job.chunkX = static_cast<std::int32_t>(chunkX);
    job.chunkZ = static_cast<std::int32_t>(chunkZ);
    job.sandId = static_cast<std::uint8_t>(Block::sand->blockID & 0xff);
    job.sandstoneId = static_cast<std::uint8_t>(Block::sandStone->blockID & 0xff);
    job.iceId = static_cast<std::uint8_t>(Block::ice->blockID & 0xff);
    job.stoneId = static_cast<std::uint8_t>(Block::stone->blockID & 0xff);
    job.waterId = static_cast<std::uint8_t>(Block::waterStill->blockID & 0xff);
    job.bedrockId = static_cast<std::uint8_t>(Block::bedrock->blockID & 0xff);

    for (int id = 0; id < 32; ++id)
    {
        const BiomeGenBase *const biome = BiomeGenBase::biomeList[id];
        if (biome != nullptr)
        {
            job.biomeTop[id] = static_cast<std::uint8_t>(biome->topBlock & 0xff);
            job.biomeFiller[id] = static_cast<std::uint8_t>(biome->fillerBlock & 0xff);
        }
        else
        {
            job.biomeTop[id] = static_cast<std::uint8_t>(Block::grass->blockID & 0xff);
            job.biomeFiller[id] = static_cast<std::uint8_t>(Block::dirt->blockID & 0xff);
        }
    }

    std::uint8_t *outBlocks = reinterpret_cast<std::uint8_t *>(blocks);
    std::uint8_t *outBiomes = reinterpret_cast<std::uint8_t *>(biomeIds);
    std::uint8_t *outColTop = reinterpret_cast<std::uint8_t *>(columnTop);

    if (!pspMeBreezeTerrain(&job, outBlocks, outBiomes, outColTop))
        pspMeBreezeChunkKernel(&job, outBlocks, outBiomes, outColTop);
}
#endif // PLATFORM_PSP
