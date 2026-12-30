#include "platform/world/ViewDistancePolicy.h"

#include "platform/PlatformTuning.h"

#if PLATFORM_PS2 || PLATFORM_PSP
#include "client/Minecraft.h"
#include "net/minecraft/src/GameSettings.h"
#include "net/minecraft/src/ChunkProvider.h"
#include "net/minecraft/src/ChunkProviderLoadOrGenerate.h"
#include "net/minecraft/src/Config.h"
#include "net/minecraft/src/IChunkProvider.h"
#include "net/minecraft/src/World.h"
#include "net/minecraft/src/WorldInfo.h"
#if PLATFORM_PSP
#include "java/Runtime.h"
#include "psp/system/PspBootstrap.h"
#endif
#endif

namespace
{
#if defined(WII_PLATFORM) || defined(CTR_PLATFORM) || PLATFORM_PC_LEGACY
// Bounds helper for the fixed-grid fine-distance ceiling below.
int_t clampInt(int_t value, int_t minimum, int_t maximum)
{
	if (value < minimum)
		return minimum;
	if (value > maximum)
		return maximum;
	return value;
}
#endif

#if PLATFORM_PS2
// The ladder lives in the same field the desktop OptiFine table uses
// (GameSettings::ofRenderDistanceFine, "ofRenderDistanceFine" in options.txt),
// so the Video Settings slider, options.txt and the renderer all read one
// value. Config::getRenderDistanceFine() is the public, already-clamped view
// of it (the same call the far plane uses); it reports the desktop fallback
// (128) until a GameSettings exists, which is before any world can run, so a
// value above the ladder is mapped back onto the default rung rather than
// silently sizing boot-time readers for a rung nobody picked.
int_t selectedFineBlocks()
{
	const int_t fine = Config::getRenderDistanceFine();
	if (fine > platformViewDistanceMaxFineBlocks())
		return PS2_VIEW_DISTANCE_DEFAULT_RADIUS * 16;
	return platformViewDistanceClampFine(fine);
}
#endif
}

int_t platformViewDistanceMinFineBlocks()
{
#if PLATFORM_PS2
	return PS2_VIEW_DISTANCE_MIN_RADIUS * 16;
#else
	// The desktop table starts at 32 blocks (Tiny) on every other backend.
	return 32;
#endif
}

int_t platformViewDistanceMaxFineBlocks()
{
#if PLATFORM_PS2
	return PS2_VIEW_DISTANCE_MAX_RADIUS * 16;
#elif PLATFORM_PSP
	if (PspBootstrap::isSlimRam())
		return 64;
	Minecraft *minecraft = Minecraft::getMinecraft();
	if (minecraft != nullptr && minecraft->theWorld != nullptr &&
	    minecraft->theWorld->getWorldInfo() != nullptr &&
	    !minecraft->theWorld->getWorldInfo()->isLimitedWorld())
		return 32; // Infinite world on 32 MB PSP Fat: 2 chunks (5x5 = 25 chunks)
	return 48; // Finite/Old/Legacy world on 32 MB PSP Fat: up to 3 chunks
#elif defined(WII_PLATFORM) || defined(CTR_PLATFORM) || PLATFORM_PC_LEGACY
	// PLATFORM_VISIBLE_CHUNK_RADIUS is authoritative on the other fixed-grid
	// backends: without this guard the fine-distance slider kept the desktop
	// 256-block ceiling, so the Video Settings screen could raise the render
	// distance -- and with it RenderGlobal's section grid -- far past the
	// fixed-grid profile this hardware runs at. (Same reasoning that used to
	// live in Config::getMaxRenderDistanceFine.)
	return clampInt(PLATFORM_VISIBLE_CHUNK_RADIUS * 16, 32, 256);
#else
	return 256;
#endif
}

int_t platformViewDistanceFineStepBlocks()
{
	// Both sliders work in 16-block stops: GameSettings::setOptionFloatValue
	// truncates the fine distance onto this grid before storing it.
	return 16;
}

int_t platformViewDistanceClampFine(int_t fineBlocks)
{
	const int_t minimum = platformViewDistanceMinFineBlocks();
	const int_t maximum = platformViewDistanceMaxFineBlocks();
	if (fineBlocks <= minimum)
		return minimum;
	if (fineBlocks >= maximum)
		return maximum;

#if PLATFORM_PS2 || PLATFORM_PSP
	// Snap onto the ladder. The radius floors anyway, but a value left between
	// stops would also leave the slider knob between positions.
	const int_t step = platformViewDistanceFineStepBlocks();
	const int_t snapped = (fineBlocks / step) * step;
	return snapped < minimum ? minimum : snapped;
#else
	// Every other backend keeps the plain 32..max clamp it always had.
	return fineBlocks;
#endif
}

int_t platformViewDistanceVisibleRadius()
{
#if PLATFORM_PS2
	// The ladder rungs are 16 blocks apart, so the radius is the fine distance
	// in chunks. Clamped by selectedFineBlocks(), i.e. always a valid rung.
	int_t radius = selectedFineBlocks() / 16;
	// A client can carry a high singleplayer rung into a server join. The
	// multiplayer path adds the deferred compressed cache and pending network
	// entities on top of the resident columns, so letting rungs 4-6 through
	// here is what pushed a 32 MB console into bad_alloc while the initial
	// Packet51 burst was still arriving. Clamp the whole pipeline (renderer
	// grid, fog, cache and unload radii) to the multiplayer budget.
	Minecraft *minecraft = Minecraft::getMinecraft();
	if (minecraft != nullptr && minecraft->gameSettings != nullptr &&
	    minecraft->gameSettings->performanceMode && radius > PS2_PERFORMANCE_VIEW_RADIUS)
		radius = PS2_PERFORMANCE_VIEW_RADIUS;
	if (minecraft != nullptr && minecraft->theWorld != nullptr &&
	    minecraft->theWorld->multiplayerWorld && radius > PS2_MP_MAX_VIEW_DISTANCE_RADIUS)
		radius = PS2_MP_MAX_VIEW_DISTANCE_RADIUS;
	return radius;
#elif PLATFORM_PSP
	const int_t maxFine = platformViewDistanceMaxFineBlocks();
	int_t fine = Config::getRenderDistanceFine();
	if (fine > maxFine)
		fine = maxFine;
	fine = platformViewDistanceClampFine(fine);
	int_t radius = fine / 16;
	const int_t maxRadius = maxFine / 16;
	if (radius > maxRadius)
		radius = maxRadius;
	if (radius < 2)
		radius = 2;
	return radius;
#else
	return PLATFORM_VISIBLE_CHUNK_RADIUS;
#endif
}

int_t platformViewDistanceVisibleDiameter()
{
	return platformViewDistanceVisibleRadius() * 2 + 1;
}

int_t platformViewDistanceChunkCacheRadius()
{
#if PLATFORM_PSP
	// Keep active chunk cache radius equal to visible radius on both Fat and Slim
	// (e.g. 7x7 = 49 chunks instead of 9x9 = 81 at 3-chunk render distance) to cut
	// per-tick chunk CPU work and border-crossing load spikes by ~40%. Slim still
	// keeps UnloadRadius = cache + 1 below so walking back-and-forth never thrashes.
	return platformViewDistanceVisibleRadius();
#elif PLATFORM_PS2
	return platformViewDistanceVisibleRadius();
#else
	return PLATFORM_CHUNK_CACHE_RADIUS;
#endif
}

int_t platformViewDistanceChunkUnloadRadius()
{
#if PLATFORM_PSP
	const int_t cache = platformViewDistanceChunkCacheRadius();
	// On 32 MB PSP Fat, evict strictly outside cache radius (5x5 = 25 chunks
	// in infinite worlds, 7x7 = 49 in finite worlds) to maximize free heap.
	if (!PspBootstrap::isSlimRam())
		return cache;
	return cache + 1;
#elif PLATFORM_PS2
	return platformViewDistanceChunkCacheRadius() + 1;
#else
	return PLATFORM_CHUNK_UNLOAD_RADIUS;
#endif
}

void platformViewDistanceApplyToWorld(Minecraft *minecraft)
{
#if PLATFORM_PS2 || PLATFORM_PSP
	if (minecraft == nullptr || minecraft->theWorld == nullptr)
		return;

	IChunkProvider *provider = minecraft->theWorld->getIChunkProvider();
	if (provider == nullptr)
		return;

	// Same concrete providers Minecraft.cpp configures at world entry; the
	// radius argument is ignored on a bounded profile, setChunkLoadRadius()
	// re-reads the retention policy (ChunkMemoryPolicy -> this file).
	if (ChunkProviderLoadOrGenerate *cplg = dynamic_cast<ChunkProviderLoadOrGenerate *>(provider))
	{
		cplg->setChunkLoadRadius(0);
	}
	else if (ChunkProvider *cp = dynamic_cast<ChunkProvider *>(provider))
	{
		cp->setChunkLoadRadius(0);
	}
#else
	(void)minecraft;
#endif
}
