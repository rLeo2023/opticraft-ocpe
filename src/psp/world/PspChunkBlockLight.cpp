#include "platform/PlatformConfig.h"

#if PLATFORM_PSP
#include "psp/world/PspChunkBlockLight.h"
#include "psp/system/PspMeOffload.h"

#include "net/minecraft/src/Block.h"
#include "net/minecraft/src/Chunk.h"
#include "net/minecraft/src/EnumSkyBlock.h"
#include "net/minecraft/src/ExtendedBlockStorage.h"
#include "net/minecraft/src/NibbleArray.h"

#include <cstdint>
#include <cstring>
#include <vector>

namespace
{
std::uint8_t g_opacity[256];
std::uint8_t g_emission[256];
std::uint32_t g_darkWord = 0u;
bool g_tablesReady = false;

void buildTables()
{
    for (int id = 0; id < 256; ++id)
    {
        int opacity = id < Block::BLOCK_REGISTRY_SIZE ? Block::lightOpacity[id] : 255;
        if (opacity < 1) opacity = 1;
        if (opacity > 15) opacity = 15;
        g_opacity[id] = static_cast<std::uint8_t>(opacity);

        int emission = id < Block::BLOCK_REGISTRY_SIZE ? Block::lightValue[id] : 0;
        if (emission < 0) emission = 0;
        if (emission > 15) emission = 15;
        g_emission[id] = static_cast<std::uint8_t>(emission);
    }
    g_darkWord = 0x01010101u * static_cast<std::uint32_t>(Block::netherrack->blockID & 0xff);
    g_tablesReady = true;
}

inline void seedCell(const std::uint8_t *column, int x, int z, int y, int emission,
                     std::uint8_t *lightAt, std::vector<std::uint16_t> levels[16],
                     std::uint32_t &sectionLit)
{
    const int cell = (y << 8) | (z << 4) | x;
    lightAt[cell] = static_cast<std::uint8_t>(emission);
    sectionLit |= 1u << (y >> 4);
    const auto passes = [&](const std::uint8_t *at) {
        return g_opacity[*at] < emission;
    };
    if ((y < 127 && passes(column + y + 1)) || (y > 0 && passes(column + y - 1)) ||
        (z < 15 && passes(column + 128 + y)) || (z > 0 && passes(column - 128 + y)) ||
        (x < 15 && passes(column + 2048 + y)) || (x > 0 && passes(column - 2048 + y)))
    {
        levels[emission].push_back(static_cast<std::uint16_t>(cell));
    }
}
} // namespace

void pspFloodNetherChunkBlockLight(const byte_t *blocks, Chunk *chunk)
{
    if (blocks == nullptr || chunk == nullptr)
        return;
    if (!g_tablesReady)
        buildTables();

    const std::uint8_t *const ids = reinterpret_cast<const std::uint8_t *>(blocks);
    static std::uint8_t s_lightOut[32768u];
    std::uint8_t *lightAt = s_lightOut;
    std::uint32_t sectionLit = pspMeNetherBlockLight(ids, g_opacity, g_emission, g_darkWord, s_lightOut);
    if (sectionLit != 0xFFFFFFFFu)
    {
        if (sectionLit == 0u)
            return;
        for (int s = 0; s < 8; ++s)
        {
            if (((sectionLit >> s) & 1u) == 0u)
                continue;
            const std::uint8_t *const slab = lightAt + (s << 12);
            ExtendedBlockStorage *section = chunk->getBlockStorageArray()[s];
            if (section == nullptr)
            {
                for (int n = 0; n < 4096; ++n)
                {
                    if (slab[n] == 0u)
                        continue;
                    chunk->setLightValue(EnumSkyBlock::Block, n & 15, (s << 4) + (n >> 8), (n >> 4) & 15, slab[n]);
                    break;
                }
                section = chunk->getBlockStorageArray()[s];
                if (section == nullptr)
                    continue;
            }
            std::vector<byte_t> &nibbles = section->getBlocklightArray().data;
            if (nibbles.size() != 2048u)
                continue;
            std::uint8_t *const out = reinterpret_cast<std::uint8_t *>(nibbles.data());
            for (int n = 0; n < 2048; ++n)
                out[n] = static_cast<std::uint8_t>(slab[n * 2] | (slab[n * 2 + 1] << 4));
        }
        return;
    }

    std::memset(s_lightOut, 0, sizeof(s_lightOut));
    std::vector<std::uint16_t> levels[16];
    sectionLit = 0u;

    // 1. Scan all 256 columns, skipping 4-byte words of pure air or netherrack.
    for (int col = 0; col < 256; ++col)
    {
        const int x = col >> 4;
        const int z = col & 15;
        const std::uint8_t *const column = ids + (col << 7);
        for (int w = 0; w < 32; ++w)
        {
            std::uint32_t word = 0u;
            std::memcpy(&word, column + (w << 2), sizeof(word));
            if (word == 0u || word == g_darkWord)
                continue;
            const std::uint8_t b0 = static_cast<std::uint8_t>(word & 0xffu);
            const std::uint8_t b1 = static_cast<std::uint8_t>((word >> 8) & 0xffu);
            const std::uint8_t b2 = static_cast<std::uint8_t>((word >> 16) & 0xffu);
            const std::uint8_t b3 = static_cast<std::uint8_t>(word >> 24);
            if ((g_emission[b0] | g_emission[b1] | g_emission[b2] | g_emission[b3]) == 0u)
                continue;
            const int baseY = w << 2;
            if (g_emission[b0] != 0u) seedCell(column, x, z, baseY + 0, g_emission[b0], lightAt, levels, sectionLit);
            if (g_emission[b1] != 0u) seedCell(column, x, z, baseY + 1, g_emission[b1], lightAt, levels, sectionLit);
            if (g_emission[b2] != 0u) seedCell(column, x, z, baseY + 2, g_emission[b2], lightAt, levels, sectionLit);
            if (g_emission[b3] != 0u) seedCell(column, x, z, baseY + 3, g_emission[b3], lightAt, levels, sectionLit);
        }
    }

    if (sectionLit == 0u)
        return;

    // 2. Flood level-by-level from 15 down to 2.
    const std::uint8_t *const opacity = g_opacity;
    for (int at = 15; at >= 2; --at)
    {
        const std::vector<std::uint16_t> &cells = levels[at];
        if (cells.empty())
            continue;
        const int below = at - 1;
        const std::uint16_t *const list = cells.data();
        const std::size_t count = cells.size();
        for (std::size_t i = 0; i < count; ++i)
        {
            const int cell = list[i];
            if (lightAt[cell] != at)
                continue;
            const std::uint8_t *const block = ids + (((cell & 15) << 11) | ((cell & 0xf0) << 3) | (cell >> 8));
            const auto reach = [&](int neighbourCell, int neighbourOffset) {
                const int cur = lightAt[neighbourCell];
                if (cur >= below)
                    return;
                const int val = at - opacity[block[neighbourOffset]];
                if (val > cur)
                {
                    lightAt[neighbourCell] = static_cast<std::uint8_t>(val);
                    levels[val].push_back(static_cast<std::uint16_t>(neighbourCell));
                    sectionLit |= 1u << (neighbourCell >> 12);
                }
            };
            if (cell >= 256)          reach(cell - 256, -1);    // y > 0
            if (cell < (127 << 8))    reach(cell + 256, 1);     // y < 127
            if ((cell & 0xf0) != 0)   reach(cell - 16, -128);   // z > 0
            if ((cell & 0xf0) != 0xf0) reach(cell + 16, 128);   // z < 15
            if ((cell & 15) != 0)     reach(cell - 1, -2048);   // x > 0
            if ((cell & 15) != 15)    reach(cell + 1, 2048);    // x < 15
        }
    }

    // 3. Write lit sections directly into ExtendedBlockStorage blocklight nibbles.
    for (int s = 0; s < 8; ++s)
    {
        if (((sectionLit >> s) & 1u) == 0u)
            continue;
        const std::uint8_t *const slab = lightAt + (s << 12);
        ExtendedBlockStorage *section = chunk->getBlockStorageArray()[s];
        if (section == nullptr)
        {
            for (int n = 0; n < 4096; ++n)
            {
                if (slab[n] == 0u)
                    continue;
                chunk->setLightValue(EnumSkyBlock::Block, n & 15, (s << 4) + (n >> 8), (n >> 4) & 15, slab[n]);
                break;
            }
            section = chunk->getBlockStorageArray()[s];
            if (section == nullptr)
                continue;
        }
        std::vector<byte_t> &nibbles = section->getBlocklightArray().data;
        if (nibbles.size() != 2048u)
            continue;
        std::uint8_t *const out = reinterpret_cast<std::uint8_t *>(nibbles.data());
        for (int n = 0; n < 2048; ++n)
            out[n] = static_cast<std::uint8_t>(slab[n * 2] | (slab[n * 2 + 1] << 4));
    }
}
#endif // PLATFORM_PSP
