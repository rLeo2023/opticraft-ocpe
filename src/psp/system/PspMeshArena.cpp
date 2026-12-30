#ifdef PSP_PLATFORM

#include "psp/system/PspMeshArena.h"
#include "psp/system/PspBootstrap.h"
#include "platform/Log.h"

#include <cstdint>
#include <cstdlib>
#include <malloc.h>

namespace
{
// 64-byte header keeps every returned payload aligned to a PSP D-cache line
// (64 bytes) for GE DMA, while storing bidirectional coalescing metadata.
struct alignas(64) Header
{
    std::uint32_t sizeUsed;
    std::uint32_t prevSize;
};
static_assert(sizeof(Header) == 64, "PspMeshArena Header must be 64-byte aligned");

constexpr std::uint32_t kUsed = 1u;
constexpr std::size_t kHeader = sizeof(Header);
constexpr std::size_t kAlign = 64u;
constexpr std::size_t kMinSplit = 256u;

std::uint8_t *g_storage = nullptr;
std::uint8_t *g_base = nullptr;
std::uint8_t *g_end = nullptr;
std::uint8_t *g_rover = nullptr;
std::size_t g_used = 0;
std::size_t g_total = 0;
bool g_tried = false;

inline Header *at(std::uint8_t *p) { return reinterpret_cast<Header *>(p); }
inline std::uint32_t sizeOf(const Header *h) { return h->sizeUsed & ~kUsed; }

bool ready()
{
    if (g_base != nullptr)
        return true;
    if (g_tried)
        return false;
    g_tried = true;

    const bool slim = PspBootstrap::isSlimRam();
    // 2.5 MB on 32 MB Fat (fallback down to 1.5 MB), 4 MB on 64 MB Slim (fallback down to 2.5 MB)
    // so PSP-3000 retains plenty of contiguous RAM for Wi-Fi/netconf/network threads.
    std::size_t bytes = slim ? (4u * 1024u * 1024u) : (2560u * 1024u);
    const std::size_t minBytes = slim ? (2560u * 1024u) : (1536u * 1024u);
    while (g_storage == nullptr && bytes >= minBytes)
    {
        g_storage = static_cast<std::uint8_t *>(memalign(kAlign, bytes));
        if (g_storage == nullptr)
            bytes -= 512u * 1024u;
    }
    if (g_storage == nullptr)
        return false;

    g_base = g_storage;
    g_total = bytes;
    g_end = g_base + bytes - kHeader;
    g_rover = g_base;

    Header *first = at(g_base);
    first->sizeUsed = static_cast<std::uint32_t>(bytes - kHeader);
    first->prevSize = 0;

    Header *last = at(g_end);
    last->sizeUsed = kUsed; // sentinel block: size 0, marked in use
    last->prevSize = first->sizeUsed;

    MC_LOG_INFO("psp", "mesh arena: %u KB (%s)\n",
                static_cast<unsigned>(bytes / 1024u), slim ? "Slim" : "Fat");
    return true;
}

inline bool owns(const void *p)
{
    const std::uint8_t *b = static_cast<const std::uint8_t *>(p);
    return g_base != nullptr && b >= (g_base + kHeader) && b < g_end;
}
} // namespace

void *pspMeshArenaAlloc(std::size_t bytes)
{
    if (bytes == 0 || !ready())
        return nullptr;
    if (bytes + kHeader > g_total)
        return nullptr;

    const std::uint32_t need = static_cast<std::uint32_t>((bytes + kHeader + (kAlign - 1u)) & ~(kAlign - 1u));
    std::uint8_t *start = (g_rover != nullptr && g_rover >= g_base && g_rover < g_end) ? g_rover : g_base;
    for (int pass = 0; pass < 2; ++pass)
    {
        std::uint8_t *p = (pass == 0) ? start : g_base;
        std::uint8_t *limit = (pass == 0) ? g_end : start;
        while (p < limit)
        {
            Header *h = at(p);
            const std::uint32_t size = sizeOf(h);
            if (!(h->sizeUsed & kUsed) && size >= need)
            {
                if (size - need >= kMinSplit)
                {
                    Header *rest = at(p + need);
                    rest->sizeUsed = size - need;
                    rest->prevSize = need;
                    at(p + size)->prevSize = size - need;
                    h->sizeUsed = need | kUsed;
                }
                else
                {
                    h->sizeUsed = size | kUsed;
                }
                const std::uint32_t allocSz = sizeOf(h);
                g_used += allocSz;
                std::uint8_t *next = p + allocSz;
                g_rover = (next < g_end) ? next : g_base;
                return p + kHeader;
            }
            p += size;
        }
    }
    return nullptr;
}

bool pspMeshArenaFree(void *ptr)
{
    if (ptr == nullptr || !owns(ptr))
        return false;

    std::uint8_t *p = static_cast<std::uint8_t *>(ptr) - kHeader;
    Header *h = at(p);
    std::uint32_t size = sizeOf(h);
    g_used -= size;

    // Immediately coalesce with free next and previous neighbors.
    Header *next = at(p + size);
    if (!(next->sizeUsed & kUsed))
        size += sizeOf(next);

    if (h->prevSize != 0)
    {
        Header *prev = at(p - h->prevSize);
        if (!(prev->sizeUsed & kUsed))
        {
            size += sizeOf(prev);
            p -= h->prevSize;
            h = prev;
        }
    }

    h->sizeUsed = size;
    at(p + size)->prevSize = size;
    if (g_rover >= p && g_rover < p + size)
        g_rover = p;
    return true;
}

std::size_t pspMeshArenaUsedBytes()
{
    return g_used;
}

std::size_t pspMeshArenaSizeBytes()
{
    return g_base != nullptr ? (g_total - kHeader) : 0u;
}

std::size_t pspMeshArenaFreeBytes()
{
    const std::size_t total = pspMeshArenaSizeBytes();
    return (total > g_used) ? (total - g_used) : 0u;
}

#endif // PSP_PLATFORM
