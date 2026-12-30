#include "WorldRenderer.h"
#include "NewFeatures.h"
#include "XRayMode.h"
#include "java/Arithmetic.h"

#include "platform/RenderAPI.h"
#include "platform/RenderTerrainAPI.h"
#include "World.h"
#include "Config.h"
#include "ConnectedTextures.h"
#include "ICamera.h"
#include "Entity.h"
#include "MathHelper.h"
#include "Block.h"
#include "RenderBlocks.h"
#include "RenderItem.h"
#include "Tessellator.h"
#include "Chunk.h"
#include "ChunkCache.h"
#include "TileEntity.h"
#include "TileEntityRenderer.h"
#include "AxisAlignedBB.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <utility>
#if PLATFORM_PSP
#include "psp/render/PspDepthOcclusion.h"
#include "ExtendedBlockStorage.h"
#include "BlockLeaves.h"
#include "ps2/render/Ps2BlockRenderInfo.h"
#endif

// Not PS2-only: PLATFORM_RENDERER_AABB_MARGIN is used unconditionally further
// down, and this header is the platform-neutral place it comes from (it only
// pulls in ps2/render/Ps2Tuning.h when PLATFORM_PS2 is set). It reached the PC build
// transitively via ChunkProvider.h, which is luck rather than design.
#include "platform/PlatformTuning.h"
#if PLATFORM_PS2
#include "ps2/diagnostics/Ps2OptimizationValidation.h"
#endif
#if PLATFORM_3DS
#include "Material.h"
#include <cmath>
#endif
#include "platform/PlatformCompat.h"
#include "platform/ExtendedProfiler.h"
#if PLATFORM_PC_LEGACY
#include "pc/render/PcLegacyStaticTileEntityMesh.h"
#endif
#ifdef PS2_PLATFORM
#include "platform/RenderTerrainStaging.h"
#endif



int_t WorldRenderer::chunksUpdated = 0;


namespace
{
	static float rendererAabbMargin()
	{
#if defined(PS2_PLATFORM) || defined(WII_PLATFORM) || defined(PSP_PLATFORM)
		// Consoles use a tuned conservative margin because their terrain clip paths
		// and fixed renderer grids differ from desktop Advanced OpenGL.
		return PLATFORM_RENDERER_AABB_MARGIN;
#else
		// OptiFine C6 uses the exact 16x16x16 section box for both frustum and
		// occlusion tests. A zero margin also makes Fancy Occlusion's "fully in
		// frustum" classification useful instead of inflating every section.
		return 0.0f;
#endif
	}
}

void WorldRenderer::eraseAllTileEntityRefs(std::vector<TileEntity *> *list, TileEntity *te)
{
	if (list == nullptr || te == nullptr)
		return;
	list->erase(std::remove(list->begin(), list->end(), te), list->end());
}

void WorldRenderer::pushUniqueTileEntityRef(std::vector<TileEntity *> *list, TileEntity *te)
{
	if (list == nullptr || te == nullptr)
		return;
	if (std::find(list->begin(), list->end(), te) == list->end())
		list->push_back(te);
}

WorldRenderer::WorldRenderer(World *world, std::vector<TileEntity *> *tileEntitiesIn, int_t posX, int_t posY, int_t posZ, int_t size, int_t glListId)
{
	worldObj      = world;
	tileEntities  = tileEntitiesIn;
	sizeWidth = sizeHeight = sizeDepth = size;
#if PLATFORM_PC || PLATFORM_3DS || PLATFORM_PSP
	glRenderList = glListId;
#else
	(void)glListId;
#endif
#ifdef WII_PLATFORM
	renderTerrainChunkHandlesCreate(terrainChunkHandles);
#endif
#ifdef WII_PLATFORM
	for (int_t p = 0; p < 2; ++p)
	{
		wiiBuildVertexCount[p] = 0;
		wiiBuildHasTexture[p] = false;
		wiiBuildHasColor[p] = false;
		wiiBuildDrew[p] = false;
		wiiPassNeedsAlphaTest[p] = true;
		wiiBuildNeedsAlphaTest[p] = false;
	}
	wiiBuildActive = false;
	wiiBuildSourceAvailability = 0u;
	wiiBuildSourceAvailabilityValid = false;
	wiiBuildPass = 0;
	wiiBuildCursor = 0;
	wiiBuildHasPass1 = false;
	wiiBuildChunkLit = false;
	wiiBuildDirtyDuringBuild = false;
	wiiStepDidWork = false;
#endif
	needsUpdate    = false;
	isChunkLit     = false;
#if PLATFORM_PC
	isWaitingOnOcclusionQuery = false;
#endif
	isVisible      = true;
	isInFrustum    = false;
#if PLATFORM_PC || PLATFORM_PS2 || PLATFORM_PSP
	isFullyInFrustum = false;
#endif
#if PLATFORM_PC_LEGACY
	pcLegacyBuildActive = false;
	pcLegacyBuildSourceAvailability = 0u;
	pcLegacyBuildSourceAvailabilityValid = false;
	pcLegacyBuildPass = 0;
	pcLegacyBuildCursor = 0;
	pcLegacyBuildHasPass1 = false;
	pcLegacyBuildChunkLit = false;
	pcLegacyStepDidWork = false;
	pcLegacyBuildDirtyDuringBuild = false;
	for (int_t face = 0; face < 6; ++face)
		pcLegacyPublishedVisibility[face] = 0x3f;
	pcLegacyCpuVisible = true;
#endif
#if PLATFORM_PC || PLATFORM_3DS
	isVisibleFromPosition = false;
	visibleFromX = 0.0;
	visibleFromY = 0.0;
	visibleFromZ = 0.0;
	needsOcclusionBoxUpdate = false;
	glOcclusionQuery = 0;
#endif
	chunkIndex     = 0;
	isInitialized  = false;
	_skipRenderPass[0] = false;
	_skipRenderPass[1] = false;
	rendererBoundingBox = nullptr;

	this->posX = -999;
	setPosition(posX, posY, posZ);
	needsUpdate = false;
	queuedForUpdate = false;

#ifdef PS2_PLATFORM
	for (int_t p = 0; p < 2; ++p)
	{
		ps2VertexCount[p] = 0;
		ps2DrawMode[p] = 7;
		ps2HasTexture[p] = false;
		ps2HasColor[p] = false;
		ps2HasNormals[p] = false;
		ps2BuildVertexCount[p] = 0;
		ps2BuildDrawMode[p] = 7;
		ps2BuildHasTexture[p] = false;
		ps2BuildHasColor[p] = false;
		ps2BuildHasNormals[p] = false;
		ps2BuildDrew[p] = false;
	}
	ps2BuildActive = false;
	ps2BuildStagingSlot = RENDER_TERRAIN_STAGING_INVALID_SLOT;
	ps2BuildSourceAvailability = 0u;
	ps2BuildSourceAvailabilityValid = false;
	ps2MissingNeighbourMask = 0u;
	ps2BuildPass = 0;
	ps2BuildCursor = 0;
	ps2BuildGreedyFace = 0;
	ps2BuildGreedySlice = 0;
	ps2BuildHasPass1 = false;
	ps2BuildDirtyDuringBuild = false;
	ps2BuildOpaqueBits.fill(0);
	ps2BuildOpaqueCount = 0;
	for (int_t face = 0; face < 6; ++face)
		ps2PublishedVisibility[face] = 0x3f;
	ps2CpuVisible = true;
	ps2StepDidWork = false;
	renderTerrainCacheReset(ps2TerrainCache);
#endif
}

WorldRenderer::~WorldRenderer()
{
	cleanup();
#ifdef PS2_PLATFORM
	renderTerrainCacheDestroy(ps2TerrainCache);
#endif
}

void WorldRenderer::removeTileEntityRenderersFromGlobalList()
{
#if PLATFORM_PC_LEGACY
	pcLegacyStaticTileEntityClearOwner(this);
	pcLegacyStaticTileEntityRenderers.clear();
#endif
	// RenderGlobal::tileEntities is a non-owning render list.  A WorldRenderer is
	// the owner of the references it contributed to that list.  When the renderer
	// is recycled, disabled or destroyed, those references must be removed before
	// the world/chunk code can invalidate and delete the TileEntity objects.
	for (TileEntity *te : tileEntityRenderers)
		eraseAllTileEntityRefs(tileEntities, te);
	tileEntityRenderers.clear();
#ifdef PS2_PLATFORM
	ps2BuildTileEntityRenderers.clear();
#endif
#ifdef WII_PLATFORM
	wiiBuildTileEntityRenderers.clear();
#endif
}

void WorldRenderer::cleanup()
{
#ifdef WII_PLATFORM
	// Native GX handles are renderer-owned. Any compatibility list block was
	// allocated lazily by this renderer and is released below after contents are
	// detached from the active world position.
#else
	// Display lists and occlusion queries come from ranges owned by
	// RenderGlobal. Deleting individual entries frees names that are reused by
	// new WorldRenderers and may then collide with model or sky display lists.
#endif
	setDontDraw();

	// rendererBoundingBox is created with AxisAlignedBB::getBoundingBox(), which
	// returns a heap allocation. Repositioning a renderer used to overwrite this
	// pointer and leak one AABB every time chunks were recycled around the player.
	delete rendererBoundingBox;
	rendererBoundingBox = nullptr;

	worldObj = nullptr;
	queuedForUpdate = false;

#ifdef PS2_PLATFORM
	// Abandon any build in progress first: the staging pair is pool storage, so
	// it must go back rather than be freed with the renderer.
	ps2ResetBuildState();
	for (int_t p = 0; p < 2; ++p)
	{
		std::vector<int_t>().swap(ps2RawBuffer[p]);
		ps2VertexCount[p] = 0;
	}
	renderTerrainCacheRelease(ps2TerrainCache);
#endif

#ifdef WII_PLATFORM
	renderTerrainChunkHandlesDestroy(terrainChunkHandles);
#endif

#if PLATFORM_PC || PLATFORM_3DS || PLATFORM_PSP
	glRenderList = 0;
#endif
#if PLATFORM_PC
	glOcclusionQuery = 0;
#endif
}

void WorldRenderer::setPosition(int_t x, int_t y, int_t z)
{
	if (x == posX && y == posY && z == posZ)
		return;

	setDontDraw();
	posX = x;
	posY = y;
	posZ = z;
	posXPlus = x + sizeWidth  / 2;
	posYPlus = y + sizeHeight / 2;
	posZPlus = z + sizeDepth  / 2;
	posXClip = x & 0x3ff;
	posYClip = y;
	posZClip = z & 0x3ff;
	posXMinus = x - posXClip;
	posYMinus = y - posYClip;
	posZMinus = z - posZClip;

	// Desktop C6 tests the exact section bounds so Fancy Occlusion can classify
	// fully-contained chunks accurately. Console backends keep their tuned
	// conservative margin because their fixed grids and clip paths are different.
	const float f = rendererAabbMargin();
	if (rendererBoundingBox == nullptr)
	{
		rendererBoundingBox = AxisAlignedBB::getBoundingBox(
			(float)x - f, (float)y - f, (float)z - f,
			(float)(x + sizeWidth) + f, (float)(y + sizeHeight) + f, (float)(z + sizeDepth) + f);
	}
	else
	{
		rendererBoundingBox->setBounds(
			(float)x - f, (float)y - f, (float)z - f,
			(float)(x + sizeWidth) + f, (float)(y + sizeHeight) + f, (float)(z + sizeDepth) + f);
	}

	// OptiFine C6 defers rebuilding the occlusion AABB list until this section
	// actually rebuilds. Repositioning a renderer grid can touch hundreds of
	// sections at once; compiling a list for every moved section here creates a
	// large synchronous spike before any useful terrain work begins.
#if PLATFORM_PC || PLATFORM_3DS
	needsOcclusionBoxUpdate = true;
	isVisibleFromPosition = false;
#endif

	markDirty();
}

#if PLATFORM_PC || PLATFORM_3DS
void WorldRenderer::updateOcclusionBox()
{
	if (!needsOcclusionBoxUpdate)
		return;

	const float f = rendererAabbMargin();
	renderBeginDisplayList(glRenderList + 2);
	RenderItem::renderAABB(AxisAlignedBB::getBoundingBoxFromPool(
		(float)posXClip - f, (float)posYClip - f, (float)posZClip - f,
		(float)(posXClip + sizeWidth) + f, (float)(posYClip + sizeHeight) + f, (float)(posZClip + sizeDepth) + f));
	renderEndDisplayList();
	needsOcclusionBoxUpdate = false;
}
#endif

void WorldRenderer::updateInFrustrum(ICamera *icamera)
{
#if PLATFORM_PS2
	// PS2 needs the three-state result for its per-section clip fast path.
	const int cls = icamera->classifyBoundingBox(rendererBoundingBox);
	isInFrustum = (cls != 0);
	isFullyInFrustum = (cls == 2);
#elif PLATFORM_WII || PLATFORM_3DS || PLATFORM_PSP
	// GX has no occlusion queries, so the stronger fully-inside classification
	// is dead work here. A plain frustum test is the complete Wii contract.
	// The 3DS joins it: Fancy Occlusion's query pair is desktop GL, and
	// isFullyInFrustum is only declared for the two backends that read it.
	isInFrustum = icamera->isBoundingBoxInFrustum(rendererBoundingBox);
#else
	if (Config::isOcclusionFancy())
	{
		const int cls = icamera->classifyBoundingBox(rendererBoundingBox);
		isInFrustum = (cls != 0);
		isFullyInFrustum = (cls == 2);
	}
	else
	{
		isInFrustum = icamera->isBoundingBoxInFrustum(rendererBoundingBox);
		isFullyInFrustum = false;
	}
#endif
}




#if !defined(PS2_PLATFORM) && !defined(WII_PLATFORM) && !PLATFORM_PC_LEGACY
#if (PLATFORM_3DS || PLATFORM_PSP) && (PLATFORM_SKIP_ENCLOSED_OPAQUE_CUBES || PLATFORM_FAST_SIMPLE_CUBE_RENDER)
namespace
{
	// 3DS takes the consoles' simple-cube fast path on the shared one-shot
	// mesher: the eligibility predicate is the same one the console render-info
	// tables compute (opaque + unit-bounds + pass 0 + default face culling,
	// solid normal-render block), cached per block id. The face mask then marks
	// which of the six neighbours is opaque through the ChunkCache fast reads.
	bool dsSimpleOpaqueCubeBuilt = false;
	bool dsSimpleOpaqueCube[Block::BLOCK_REGISTRY_SIZE];

	bool dsIsUnitBounds(const Block *block)
	{
		constexpr float epsilon = 0.0000001f;
		return std::fabs(block->minX) <= epsilon && std::fabs(block->minY) <= epsilon &&
			std::fabs(block->minZ) <= epsilon && std::fabs(block->maxX - 1.0f) <= epsilon &&
			std::fabs(block->maxY - 1.0f) <= epsilon && std::fabs(block->maxZ - 1.0f) <= epsilon;
	}

	bool dsIsSimpleOpaqueCube(int_t blockId)
	{
		if (!dsSimpleOpaqueCubeBuilt)
		{
			dsSimpleOpaqueCubeBuilt = true;
			for (int_t id = 0; id < Block::BLOCK_REGISTRY_SIZE; ++id)
			{
				Block *block = Block::blocksList[id];
				dsSimpleOpaqueCube[id] = block != nullptr &&
					Block::opaqueCubeLookup[id] && Block::usesDefaultFaceCullingLookup[id] &&
					block->blockMaterial != nullptr && block->blockMaterial->getIsSolid() &&
					block->renderAsNormalBlock() && block->getRenderType() == 0 &&
					block->getRenderBlockPass() == 0 && dsIsUnitBounds(block);
			}
		}
		return dsSimpleOpaqueCube[blockId & (Block::BLOCK_REGISTRY_SIZE - 1)];
	}

	std::uint8_t dsExposedCubeFaceMask(ChunkCache &cache, int_t x, int_t y, int_t z)
	{
		std::uint8_t opaqueMask = 0;
		if (cache.isBlockOpaqueCube(x, y - 1, z)) opaqueMask |= 1u << 0;
		if (cache.isBlockOpaqueCube(x, y + 1, z)) opaqueMask |= 1u << 1;
		if (cache.isBlockOpaqueCube(x, y, z - 1)) opaqueMask |= 1u << 2;
		if (cache.isBlockOpaqueCube(x, y, z + 1)) opaqueMask |= 1u << 3;
		if (cache.isBlockOpaqueCube(x - 1, y, z)) opaqueMask |= 1u << 4;
		if (cache.isBlockOpaqueCube(x + 1, y, z)) opaqueMask |= 1u << 5;
		return static_cast<std::uint8_t>((~opaqueMask) & 0x3fu);
	}
}
#endif

#if PLATFORM_PSP
namespace
{
	// Single-owner incremental Y-slice chunk mesh builder for PSP (zero per-renderer RAM cost).
	struct PspIncrementalBuild
	{
		WorldRenderer *owner = nullptr;
		int nextY = 0;
		bool hasOtherPass = false;
		bool drewPass0 = false;
		bool drewPass1 = false;
		bool needsAlphaTest0 = false;
		bool hasNonLeafAlphaTest0 = false;
		bool dirtyDuringBuild = false;
		RenderCapturedMesh stagedPass0;
		RenderCapturedMesh stagedPass1;
		std::vector<TessellatorTextureMesh> stagedExtra0;
		std::vector<TessellatorTextureMesh> stagedExtra1;
		std::vector<TileEntity *> rebuiltTileEntities;
		std::uint8_t openGrid[4096] = {};
		int openCount = 0;

		void reset()
		{
			owner = nullptr;
			nextY = 0;
			hasOtherPass = false;
			drewPass0 = false;
			drewPass1 = false;
			needsAlphaTest0 = false;
			hasNonLeafAlphaTest0 = false;
			dirtyDuringBuild = false;
			stagedPass0.clear();
			stagedPass1.clear();
			stagedExtra0.clear();
			stagedExtra1.clear();
			rebuiltTileEntities.clear();
			openCount = 0;
		}
	};

	static PspIncrementalBuild s_pspInc;

	inline int pspClassifyPrimBucket(const std::uint8_t *srcBytes, int stride, int i)
	{
		const float *p0 = reinterpret_cast<const float *>(srcBytes + static_cast<std::size_t>(i) * stride);
		const float *p1 = reinterpret_cast<const float *>(srcBytes + static_cast<std::size_t>(i + 1) * stride);
		const float *p2 = reinterpret_cast<const float *>(srcBytes + static_cast<std::size_t>(i + 2) * stride);

		if (p0[1] == p1[1] && p1[1] == p2[1])
		{
			const float ny = (p1[2] - p0[2]) * (p2[0] - p0[0]) - (p1[0] - p0[0]) * (p2[2] - p0[2]);
			if (ny < 0.0f) return 0;
			if (ny > 0.0f) return 1;
		}
		else if (p0[2] == p1[2] && p1[2] == p2[2])
		{
			const float nz = (p1[0] - p0[0]) * (p2[1] - p0[1]) - (p1[1] - p0[1]) * (p2[0] - p0[0]);
			if (nz < 0.0f) return 2;
			if (nz > 0.0f) return 3;
		}
		else if (p0[0] == p1[0] && p1[0] == p2[0])
		{
			const float nx = (p1[1] - p0[1]) * (p2[2] - p0[2]) - (p1[2] - p0[2]) * (p2[1] - p0[1]);
			if (nx < 0.0f) return 4;
			if (nx > 0.0f) return 5;
		}
		return 6;
	}


	// Merge uninterrupted runs of coplanar, identically colored/lit still water
	// top faces (strictly 2x2 / 2x1 / 1x2 inside the 2x2 water region of terrain.png,
	// preserving 100% vanilla translucent water appearance and zero atlas bleed).
	void pspMergeWaterTops(RenderCapturedMesh &mesh, int tile)
	{
		if (tile < 0 || tile > 255 || mesh.primitive != RenderPrimitive::Quads ||
			mesh.positionShort || mesh.stride != 32 ||
			!mesh.hasTexture || mesh.texCoordOffset != 12 ||
			!mesh.hasColor || mesh.colorOffset != 20 ||
			mesh.vertexCount < 8 || (mesh.vertexCount % 4) != 0)
			return;
		constexpr std::size_t stride = 8; // 32 bytes / sizeof(int32_t)
		constexpr std::size_t quad = 32;  // 4 verts * 8 words
		if (mesh.raw.size() != static_cast<std::size_t>(mesh.vertexCount) * stride)
			return;
		const float u = static_cast<float>(tile & 15) / 16.0f;
		const float v = static_cast<float>(tile >> 4) / 16.0f;
		constexpr float span = 1.0f / 16.0f;
		auto readF = [](const std::int32_t *p) { float f; std::memcpy(&f, p, 4); return f; };
		auto writeF = [](std::int32_t *p, float f) { std::memcpy(p, &f, 4); };
		auto approx = [](float a, float b) { return std::fabs(a - b) <= 1e-5f; };
		const bool hasBright = mesh.hasBrightness;
		auto isEligible = [&](const std::int32_t *p) -> bool
		{
			const float x = readF(p);
			const float y = readF(p + 1);
			const float z = readF(p + 2);
			if (!(x >= 0.0f && x < 16.0f && y > 0.0f && y < 16.0f && z >= 0.0f && z < 16.0f))
				return false;
			if (x != std::floor(x) || z != std::floor(z) || y == std::floor(y))
				return false;
			static const int dx[4] = { 0, 0, 1, 1 };
			static const int dz[4] = { 0, 1, 1, 0 };
			for (std::size_t i = 0; i < 4; ++i)
			{
				const std::int32_t *a = p + i * stride;
				if (readF(a) != x + static_cast<float>(dx[i]) ||
					readF(a + 1) != y ||
					readF(a + 2) != z + static_cast<float>(dz[i]) ||
					!approx(readF(a + 3), u + static_cast<float>(dx[i]) * span) ||
					!approx(readF(a + 4), v + static_cast<float>(dz[i]) * span) ||
					a[5] != p[5] ||
					(hasBright && a[7] != p[7]))
					return false;
			}
			return true;
		};

		std::size_t out = 0;
		std::size_t in = 0;
		const std::size_t totalWords = mesh.raw.size();
		while (in < totalWords)
		{
			if (!isEligible(mesh.raw.data() + in))
			{
				if (out != in)
					std::memmove(mesh.raw.data() + out, mesh.raw.data() + in, quad * sizeof(std::int32_t));
				out += quad;
				in += quad;
				continue;
			}
			short cells[256];
			for (short &c : cells) c = -1;
			bool consumed[256] = {};
			unsigned count = 0;
			const std::int32_t height = mesh.raw[in + 1];
			const std::int32_t color = mesh.raw[in + 5];
			const std::int32_t bright = hasBright ? mesh.raw[in + 7] : 0;
			while (count < 256 && in + static_cast<std::size_t>(count) * quad < totalWords)
			{
				const std::int32_t *p = mesh.raw.data() + in + static_cast<std::size_t>(count) * quad;
				if (count > 0)
				{
					if (p[1] != height || p[5] != color || (hasBright && p[7] != bright) || !isEligible(p))
						break;
				}
				const unsigned cell = static_cast<unsigned>(readF(p)) + 16u * static_cast<unsigned>(readF(p + 2));
				if (cells[cell] >= 0)
					break;
				cells[cell] = static_cast<short>(count++);
			}
			for (unsigned q = 0; q < count; ++q)
			{
				if (consumed[q])
					continue;
				std::int32_t *p = mesh.raw.data() + in + static_cast<std::size_t>(q) * quad;
				const int x = static_cast<int>(readF(p));
				const int z = static_cast<int>(readF(p + 2));
				auto avail = [&](int cx, int cz) -> int
				{
					if (cx >= 16 || cz >= 16)
						return -1;
					const int n = cells[cx + 16 * cz];
					return (n > static_cast<int>(q) && !consumed[n]) ? n : -1;
				};
				const int right = avail(x + 1, z);
				const int below = avail(x, z + 1);
				const int diag = avail(x + 1, z + 1);
				int width = 1, depth = 1;
				if (right >= 0 && below >= 0 && diag >= 0)
				{
					consumed[right] = consumed[below] = consumed[diag] = true;
					width = 2; depth = 2;
				}
				else if (right >= 0)
				{
					consumed[right] = true;
					width = 2;
				}
				else if (below >= 0)
				{
					consumed[below] = true;
					depth = 2;
				}
				if (width == 2 || depth == 2)
				{
					const int dx[4] = { 0, 0, width, width };
					const int dz[4] = { 0, depth, depth, 0 };
					for (std::size_t i = 0; i < 4; ++i)
					{
						writeF(p + i * stride, static_cast<float>(x + dx[i]));
						writeF(p + i * stride + 2, static_cast<float>(z + dz[i]));
						writeF(p + i * stride + 3, u + static_cast<float>(dx[i]) * span);
						writeF(p + i * stride + 4, v + static_cast<float>(dz[i]) * span);
					}
				}
				if (out != in + static_cast<std::size_t>(q) * quad)
					std::memmove(mesh.raw.data() + out, p, quad * sizeof(std::int32_t));
				out += quad;
			}
			in += static_cast<std::size_t>(count) * quad;
		}
		if (out < totalWords)
		{
			mesh.raw.resize(out);
			mesh.vertexCount = static_cast<int>(out / stride);
		}
	}

	void pspFreeMergedMesh(RenderCapturedMesh &mesh, int bucketFirst[7], int bucketCount[7])
	{
		renderReleaseCapturedVbo(mesh);
		mesh.clear();
		std::vector<std::int32_t>().swap(mesh.raw);
		for (int b = 0; b < 7; ++b)
		{
			bucketFirst[b] = 0;
			bucketCount[b] = 0;
		}
	}

	void pspBuildMergedOpaqueBuckets(const RenderCapturedMesh &src, RenderCapturedMesh &outMesh, int bucketFirst[7], int bucketCount[7])
	{
		if (src.empty() || src.stride <= 0)
		{
			pspFreeMergedMesh(outMesh, bucketFirst, bucketCount);
			return;
		}

		const int vertsPerPrim = (src.primitive == RenderPrimitive::Quads) ? 4 :
		                         (src.primitive == RenderPrimitive::Triangles ? 3 : 0);
		// Pack into PSP GE native T2F_C4UB_V3F order (u, v, color, x, y, z; 24B stride)
		// so PSPGL avoids per-vertex CPU attribute swizzling on every glDrawArrays().
		const bool geNativeT2C4V3 = (!src.hasNormals && !src.positionShort && src.stride == 32 &&
		                             src.hasTexture && src.texCoordOffset == 12 &&
		                             src.hasColor && src.colorOffset == 20);
		const bool compact24 = (!src.hasNormals && !src.positionShort && src.stride == 32);
		const int outStride = compact24 ? 24 : src.stride;
		const int srcIntsPerVert = src.stride / 4;
		const int outIntsPerVert = outStride / 4;

		if (vertsPerPrim == 0 || (src.vertexCount % vertsPerPrim) != 0 || src.positionShort || (src.stride % 4) != 0)
		{
			pspFreeMergedMesh(outMesh, bucketFirst, bucketCount);
			outMesh = src;
			bucketFirst[6] = 0;
			bucketCount[6] = src.vertexCount;
			renderUploadCapturedVbo(outMesh);
			return;
		}

		const std::uint8_t *srcBytes = reinterpret_cast<const std::uint8_t *>(src.raw.data());
		const std::int32_t *srcInts = src.raw.data();
		const int primTotal = src.vertexCount / vertsPerPrim;

		static std::vector<std::uint8_t> s_primBuckets;
		s_primBuckets.resize(static_cast<std::size_t>(primTotal));

		int primCounts[7] = { 0, 0, 0, 0, 0, 0, 0 };
		for (int p = 0; p < primTotal; ++p)
		{
			const int b = pspClassifyPrimBucket(srcBytes, src.stride, p * vertsPerPrim);
			s_primBuckets[static_cast<std::size_t>(p)] = static_cast<std::uint8_t>(b);
			primCounts[b]++;
		}

		int runningVert = 0;
		std::size_t writeOffsets[7] = { 0, 0, 0, 0, 0, 0, 0 };
		for (int b = 0; b < 7; ++b)
		{
			bucketFirst[b] = runningVert;
			bucketCount[b] = primCounts[b] * vertsPerPrim;
			writeOffsets[b] = static_cast<std::size_t>(runningVert) * static_cast<std::size_t>(outIntsPerVert);
			runningVert += bucketCount[b];
		}

		if (src.primitive == RenderPrimitive::Triangles && !src.hasNormals && !src.positionShort &&
			src.hasTexture && src.hasColor &&
			renderUploadPspBucketsCompact16(src, s_primBuckets.data(), primTotal, bucketFirst, outMesh))
		{
			return;
		}
		static std::vector<std::int32_t> s_pspBucketRaw;
		renderReleaseCapturedVbo(outMesh);
		const std::size_t totalInts = static_cast<std::size_t>(runningVert) * static_cast<std::size_t>(outIntsPerVert);
		outMesh.clear();
		if (s_pspBucketRaw.capacity() < totalInts)
			s_pspBucketRaw.reserve(totalInts);
		s_pspBucketRaw.resize(totalInts);
		outMesh.vertexCount = runningVert;
		outMesh.stride = outStride;
		outMesh.primitive = src.primitive;
		outMesh.positionShort = src.positionShort;
		outMesh.positionOffset = geNativeT2C4V3 ? 12 : 0;
		outMesh.hasTexture = src.hasTexture;
		outMesh.texCoordOffset = geNativeT2C4V3 ? 0 : src.texCoordOffset;
		outMesh.hasColor = src.hasColor;
		outMesh.colorOffset = geNativeT2C4V3 ? 8 : src.colorOffset;
		outMesh.hasNormals = compact24 ? false : src.hasNormals;
		outMesh.normalOffset = compact24 ? 0 : src.normalOffset;
		outMesh.hasBrightness = compact24 ? false : src.hasBrightness;
		outMesh.brightnessOffset = compact24 ? 0 : src.brightnessOffset;

		std::int32_t *stagingBase = s_pspBucketRaw.data();
		for (int p = 0; p < primTotal; ++p)
		{
			const int b = s_primBuckets[static_cast<std::size_t>(p)];
			std::int32_t *dstPtr = stagingBase + writeOffsets[b];
			const int baseVert = p * vertsPerPrim;
			for (int v = 0; v < vertsPerPrim; ++v)
			{
				const std::int32_t *vSrc = srcInts + static_cast<std::size_t>(baseVert + v) * srcIntsPerVert;
				if (geNativeT2C4V3)
				{
					dstPtr[0] = vSrc[3]; // u
					dstPtr[1] = vSrc[4]; // v
					dstPtr[2] = vSrc[5]; // color (ABGR8)
					dstPtr[3] = vSrc[0]; // x
					dstPtr[4] = vSrc[1]; // y
					dstPtr[5] = vSrc[2]; // z
				}
				else
				{
					for (int k = 0; k < outIntsPerVert; ++k)
						dstPtr[k] = vSrc[k];
				}
				dstPtr += outIntsPerVert;
			}
			writeOffsets[b] += static_cast<std::size_t>(vertsPerPrim * outIntsPerVert);
		}

		outMesh.raw.swap(s_pspBucketRaw);
		renderUploadCapturedVbo(outMesh);
		if (outMesh.pspVbo != 0 && !outMesh.raw.empty())
			s_pspBucketRaw.swap(outMesh.raw);
	}

	// Fast 16x16x16 section face-to-face connectivity flood-fill (adapted from
	// Minecraft-beta-1.7.3-PSP-main/src/core/visibility.cpp).
	void pspComputeSectionConnectivity(const std::uint8_t open[4096], int openCount, std::array<std::uint8_t, 6> &outConn)
	{
		if (openCount <= 0)
		{
			outConn.fill(0);
			return;
		}
		if (openCount >= 4096)
		{
			outConn.fill(0x3f);
			return;
		}

		static std::uint8_t visited[4096];
		static std::uint16_t stack[4096];
		std::memset(visited, 0, sizeof(visited));
		outConn.fill(0);

		for (int start = 0; start < 4096; ++start)
		{
			if (!open[start] || visited[start])
				continue;
			std::uint8_t faces = 0;
			int sp = 0;
			stack[sp++] = static_cast<std::uint16_t>(start);
			visited[start] = 1;
			while (sp > 0)
			{
				const int c = stack[--sp];
				const int x = c >> 8;
				const int z = (c >> 4) & 15;
				const int y = c & 15;
				if (y == 0)  faces |= 1u << 0;
				if (y == 15) faces |= 1u << 1;
				if (z == 0)  faces |= 1u << 2;
				if (z == 15) faces |= 1u << 3;
				if (x == 0)  faces |= 1u << 4;
				if (x == 15) faces |= 1u << 5;

				int n;
				if (y > 0)  { n = c - 1;   if (open[n] && !visited[n]) { visited[n] = 1; stack[sp++] = static_cast<std::uint16_t>(n); } }
				if (y < 15) { n = c + 1;   if (open[n] && !visited[n]) { visited[n] = 1; stack[sp++] = static_cast<std::uint16_t>(n); } }
				if (z > 0)  { n = c - 16;  if (open[n] && !visited[n]) { visited[n] = 1; stack[sp++] = static_cast<std::uint16_t>(n); } }
				if (z < 15) { n = c + 16;  if (open[n] && !visited[n]) { visited[n] = 1; stack[sp++] = static_cast<std::uint16_t>(n); } }
				if (x > 0)  { n = c - 256; if (open[n] && !visited[n]) { visited[n] = 1; stack[sp++] = static_cast<std::uint16_t>(n); } }
				if (x < 15) { n = c + 256; if (open[n] && !visited[n]) { visited[n] = 1; stack[sp++] = static_cast<std::uint16_t>(n); } }
			}
			for (int f = 0; f < 6; ++f)
			{
				if (faces & (1u << f))
					outConn[static_cast<std::size_t>(f)] |= faces;
			}
		}
	}
}

void WorldRenderer::renderOpaqueBucketsPSP(unsigned int visibleFaceMask, float translateX, float translateY, float translateZ) const
{
	int firsts[7];
	int counts[7];
	int rangeCount = 0;

	if (!pspOpaqueMerged.empty())
	{
		for (int b = 0; b < 7; ++b)
		{
			if ((visibleFaceMask & (1u << b)) == 0 || pspBucketCount[b] <= 0)
				continue;
			// Merge contiguous visible bucket ranges into a single glDrawArrays call.
			if (rangeCount > 0 && firsts[rangeCount - 1] + counts[rangeCount - 1] == pspBucketFirst[b])
				counts[rangeCount - 1] += pspBucketCount[b];
			else
			{
				firsts[rangeCount] = pspBucketFirst[b];
				counts[rangeCount] = pspBucketCount[b];
				++rangeCount;
			}
		}
	}

	if (rangeCount == 0 && pspOpaqueExtraMeshes.empty())
		return;

	renderPushMatrix();
	renderTranslate(translateX, translateY, translateZ);
	if (rangeCount > 0)
		(void)renderDrawCapturedRanges(pspOpaqueMerged, firsts, counts, rangeCount);
	if (!pspOpaqueExtraMeshes.empty())
	{
		for (const TessellatorTextureMesh &group : pspOpaqueExtraMeshes)
		{
			renderBindTexture(group.textureId);
			(void)renderDrawCaptured(group.mesh);
		}
		renderBindTexture(ConnectedTextures::getTerrainTextureId());
	}
	renderPopMatrix();
}

bool WorldRenderer::isTerrainBuildInProgress() const
{
	return s_pspInc.owner == this;
}

void WorldRenderer::pspCancelIncrementalBuild()
{
	if (s_pspInc.owner == this)
		s_pspInc.reset();
}
#endif

void WorldRenderer::updateRenderer()
{
	if (!needsUpdate)
		return;
#if PLATFORM_PSP
	pspLastStepDidWork = false;

	const std::uint64_t pspStartUs = PlatformCompat::getMonotonicMicros();
	const int_t x0 = posX,             y0 = posY,              z0 = posZ;
	const int_t x1 = posX + sizeWidth, y1 = posY + sizeHeight, z1 = posZ + sizeDepth;

	if (s_pspInc.owner != this)
	{
		if (s_pspInc.owner != nullptr)
		{
			if (!urgentRebuild)
				return;
			s_pspInc.reset();
		}

		// Ensure 3x3 neighbor chunks are present; non-urgent builds skip missing off-edge chunks.
		const int_t ccx0 = JavaArithmetic::intShr(posX - 1, 4);
		const int_t ccx1 = JavaArithmetic::intShr(posX + sizeWidth + 1, 4);
		const int_t ccz0 = JavaArithmetic::intShr(posZ - 1, 4);
		const int_t ccz1 = JavaArithmetic::intShr(posZ + sizeDepth + 1, 4);
		for (int_t ccx = ccx0; ccx <= ccx1; ++ccx)
		{
			for (int_t ccz = ccz0; ccz <= ccz1; ++ccz)
			{
				if (!worldObj->chunkExists(ccx, ccz))
				{
					if (urgentRebuild)
						worldObj->getChunkFromChunkCoords(ccx, ccz);
					if (!worldObj->chunkExists(ccx, ccz))
						return;
				}
			}
		}

		// Empty-section early-out: skip ChunkCache and 4096-block scan completely.
		Chunk *centerChunk = worldObj->getChunkFromChunkCoords(JavaArithmetic::intShr(x0, 4), JavaArithmetic::intShr(z0, 4));
		if (centerChunk != nullptr && centerChunk->getAreLevelsEmpty(y0, y1 - 1))
		{
			pspFreeMergedMesh(pspOpaqueMerged, pspBucketFirst, pspBucketCount);
			std::vector<TessellatorTextureMesh>().swap(pspOpaqueExtraMeshes);
			for (TileEntity *te : tileEntityRenderers)
				eraseAllTileEntityRefs(tileEntities, te);
			tileEntityRenderers.clear();
			pspPass0NeedsAlphaTest = false;
			pspPass0HasNonLeafAlphaTest = false;
			_skipRenderPass[0] = true;
			_skipRenderPass[1] = true;
			pspSectionConn.fill(0x3f);
			pspOccluderCount = 0;
			isChunkLit = false;
			isInitialized = true;
			needsUpdate = false;
			pspLastStepDidWork = true;
			return;
		}

		// Solid-enclosed interior section early-out: skip ChunkCache and 4096-block scan.
		if (centerChunk != nullptr && !XRayMode::active() &&
			sizeWidth == 16 && sizeHeight == 16 && sizeDepth == 16 &&
			y0 >= 16 && y1 <= 240)
		{
			const int_t cx = JavaArithmetic::intShr(x0, 4);
			const int_t cz = JavaArithmetic::intShr(z0, 4);
			const int secY = y0 >> 4;
			ExtendedBlockStorage *const *storage = centerChunk->getBlockStorageArray();
			ExtendedBlockStorage *sec = storage[secY];
			bool solidEnclosed = (sec != nullptr && !sec->getIsEmpty() &&
				sec->getBlockMSBArray() == nullptr &&
				sec->func_48692_g().size() == 4096);
			if (solidEnclosed)
			{
				const std::uint8_t *lsb = reinterpret_cast<const std::uint8_t *>(sec->func_48692_g().data());
				for (int i = 0; i < 4096; ++i)
				{
					const std::uint8_t id = lsb[i];
					if (!Block::opaqueCubeLookup[id] || Block::isBlockContainer[id])
					{
						solidEnclosed = false;
						break;
					}
				}
			}
			auto getSolidLsb = [](ExtendedBlockStorage *nsec) -> const std::uint8_t *
			{
				if (nsec == nullptr || nsec->getIsEmpty() ||
					nsec->getBlockMSBArray() != nullptr ||
					nsec->func_48692_g().size() != 4096)
					return nullptr;
				return reinterpret_cast<const std::uint8_t *>(nsec->func_48692_g().data());
			};
			if (solidEnclosed)
			{
				const std::uint8_t *below = getSolidLsb(storage[secY - 1]);
				const std::uint8_t *above = getSolidLsb(storage[secY + 1]);
				Chunk *cNegX = worldObj->getChunkFromChunkCoords(cx - 1, cz);
				Chunk *cPosX = worldObj->getChunkFromChunkCoords(cx + 1, cz);
				Chunk *cNegZ = worldObj->getChunkFromChunkCoords(cx, cz - 1);
				Chunk *cPosZ = worldObj->getChunkFromChunkCoords(cx, cz + 1);
				const std::uint8_t *negX = (cNegX != nullptr) ? getSolidLsb(cNegX->getBlockStorageArray()[secY]) : nullptr;
				const std::uint8_t *posX = (cPosX != nullptr) ? getSolidLsb(cPosX->getBlockStorageArray()[secY]) : nullptr;
				const std::uint8_t *negZ = (cNegZ != nullptr) ? getSolidLsb(cNegZ->getBlockStorageArray()[secY]) : nullptr;
				const std::uint8_t *posZ = (cPosZ != nullptr) ? getSolidLsb(cPosZ->getBlockStorageArray()[secY]) : nullptr;
				if (!below || !above || !negX || !posX || !negZ || !posZ)
				{
					solidEnclosed = false;
				}
				else
				{
					for (int i = 0; i < 256; ++i)
					{
						if (!Block::opaqueCubeLookup[below[(15 << 8) + i]] ||
							!Block::opaqueCubeLookup[above[i]])
						{
							solidEnclosed = false;
							break;
						}
					}
					for (int ly = 0; solidEnclosed && ly < 16; ++ly)
					{
						const int yBase = ly << 8;
						for (int k = 0; k < 16; ++k)
						{
							if (!Block::opaqueCubeLookup[negX[yBase | (k << 4) | 15]] ||
								!Block::opaqueCubeLookup[posX[yBase | (k << 4)]] ||
								!Block::opaqueCubeLookup[negZ[yBase | (15 << 4) | k]] ||
								!Block::opaqueCubeLookup[posZ[yBase | k]])
							{
								solidEnclosed = false;
								break;
							}
						}
					}
				}
			}
			if (solidEnclosed)
			{
				pspFreeMergedMesh(pspOpaqueMerged, pspBucketFirst, pspBucketCount);
				std::vector<TessellatorTextureMesh>().swap(pspOpaqueExtraMeshes);
				pspPass0NeedsAlphaTest = false;
				pspPass0HasNonLeafAlphaTest = false;
				for (TileEntity *te : tileEntityRenderers)
					eraseAllTileEntityRefs(tileEntities, te);
				tileEntityRenderers.clear();
				_skipRenderPass[0] = true;
				_skipRenderPass[1] = true;
				pspSectionConn.fill(0);
				pspOccluders[0] = PspDepthOcclusion::packBox(0, 0, 0, 8, 8, 8);
				pspOccluderCount = 1;
				isChunkLit = false;
				isInitialized = true;
				needsUpdate = false;
				pspLastStepDidWork = true;
				return;
			}
		}

		s_pspInc.reset();
		s_pspInc.owner = this;
		Chunk::isLit = false;
	}

	if (s_pspInc.nextY < sizeHeight)
	{
		const int_t margin = 1;
		ChunkCache chunkcache(worldObj, x0 - margin, y0 - margin, z0 - margin,
		                                x1 + margin, y1 + margin, z1 + margin);
		RenderBlocks renderblocks(&chunkcache);
		Tessellator *tessellator = &Tessellator::instance;

		int slicesThisCall = 0;
		bool open0 = false;
		bool drew0 = false;
		static std::vector<std::uint16_t> s_pass1Coords;
		s_pass1Coords.clear();
		const std::uint64_t stepBudgetUs = urgentRebuild
			? (static_cast<std::uint64_t>(PLATFORM_URGENT_MESH_BUDGET_MS) * 1000ULL)
			: (static_cast<std::uint64_t>(PLATFORM_CHUNK_BUILD_BUDGET_MS) * 1000ULL);
		while (s_pspInc.nextY < sizeHeight)
		{
			const int_t y = y0 + s_pspInc.nextY;

			for (int_t z = z0; z < z1; ++z)
			{
				for (int_t x = x0; x < x1; ++x)
				{
					const int_t id = chunkcache.getBlockId(x, y, z);
					const int lx = x - x0;
					const int ly = y - y0;
					const int lz = z - z0;
					const bool isOpen = (id <= 0) || !Block::opaqueCubeLookup[id & (Block::BLOCK_REGISTRY_SIZE - 1)];
					s_pspInc.openGrid[(lx << 8) | (lz << 4) | ly] = isOpen ? 1u : 0u;
					s_pspInc.openCount += isOpen ? 1 : 0;

					if (id <= 0)
						continue;
					if (XRayMode::active() && !XRayMode::isVisibleBlock(id))
						continue;

					if (Block::isBlockContainer[id])
					{
						TileEntity *te = chunkcache.getBlockTileEntity(x, y, z);
						if (te != nullptr && TileEntityRenderer::instance.hasSpecialRenderer(te) &&
							std::find(s_pspInc.rebuiltTileEntities.begin(), s_pspInc.rebuiltTileEntities.end(), te) == s_pspInc.rebuiltTileEntities.end())
							s_pspInc.rebuiltTileEntities.push_back(te);
					}

					Block *block = Block::blocksList[id];
					const Ps2BlockRenderInfo &pspBlockInfo = ps2GetBlockRenderInfo(id);
					const int_t blockPass = pspBlockInfo.renderPass;
					if (blockPass != 0)
					{
						s_pass1Coords.push_back(static_cast<std::uint16_t>((lx << 8) | (lz << 4) | ly));
						s_pspInc.hasOtherPass = true;
						continue;
					}

					if (!open0)
					{
						open0 = true;
						tessellator->startDrawingQuads();
						tessellator->setTranslationD(-static_cast<double>(posX), -static_cast<double>(posY), -static_cast<double>(posZ));
					}

					const bool simpleCube = pspBlockInfo.simpleOpaqueCube;
					if (!simpleCube && !Block::opaqueCubeLookup[id & (Block::BLOCK_REGISTRY_SIZE - 1)])
					{
						s_pspInc.needsAlphaTest0 = true;
						if (id != Block::leaves->blockID)
							s_pspInc.hasNonLeafAlphaTest0 = true;
					}
					unsigned char exposedFaceMask = 0x3f;
					if (simpleCube)
					{
						exposedFaceMask = dsExposedCubeFaceMask(chunkcache, x, y, z);
	#if PLATFORM_SKIP_ENCLOSED_OPAQUE_CUBES
						if (exposedFaceMask == 0)
							continue;
	#endif
					}
	#if PLATFORM_FAST_SIMPLE_CUBE_RENDER
					if (simpleCube)
						drew0 |= renderblocks.renderSimpleOpaqueCube3ds(block, x, y, z, exposedFaceMask);
					else
						drew0 |= renderblocks.renderBlockByRenderType(block, x, y, z);
	#else
					drew0 |= renderblocks.renderBlockByRenderType(block, x, y, z);
	#endif
				}
			}

			++s_pspInc.nextY;
			++slicesThisCall;

			if (s_pspInc.nextY < sizeHeight && slicesThisCall >= 1)
			{
				const std::uint64_t elapsedUs = PlatformCompat::getMonotonicMicros() - pspStartUs;
				if (elapsedUs >= stepBudgetUs)
					break;
			}
		}

		if (open0)
		{
			tessellator->captureTextureGroups(s_pspInc.stagedExtra0, true);
			(void)tessellator->capture(s_pspInc.stagedPass0, true);
			tessellator->setTranslationD(0.0, 0.0, 0.0);
			if (drew0)
				s_pspInc.drewPass0 = true;
		}

		if (!s_pass1Coords.empty())
		{
			bool open1 = false;
			bool drew1 = false;
			for (std::uint16_t packed : s_pass1Coords)
			{
				const int_t x = x0 + ((packed >> 8) & 15);
				const int_t z = z0 + ((packed >> 4) & 15);
				const int_t y = y0 + (packed & 15);
				const int_t id = chunkcache.getBlockId(x, y, z);
				if (id <= 0)
					continue;
				Block *block = Block::blocksList[id];
				if (block->getRenderBlockPass() != 1)
					continue;
				if (!open1)
				{
					open1 = true;
					tessellator->startDrawingQuads();
					tessellator->setTranslationD(-static_cast<double>(posX), -static_cast<double>(posY), -static_cast<double>(posZ));
				}
				drew1 |= renderblocks.renderBlockByRenderType(block, x, y, z);
			}
			if (open1)
			{
				tessellator->captureTextureGroups(s_pspInc.stagedExtra1, true);
				(void)tessellator->capture(s_pspInc.stagedPass1, true);
				tessellator->setTranslationD(0.0, 0.0, 0.0);
				if (drew1)
					s_pspInc.drewPass1 = true;
			}
		}


		if (s_pspInc.nextY < sizeHeight)
		{
			pspLastStepDidWork = true;
			return;
		}
		if (!urgentRebuild && slicesThisCall > 0 &&
			(!s_pspInc.stagedPass0.empty() || !s_pspInc.stagedExtra0.empty() ||
			 !s_pspInc.stagedPass1.empty() || !s_pspInc.stagedExtra1.empty()))
		{
			pspLastStepDidWork = true;
			return;
		}
	}

	// Build complete: publish pass 0 (opaque) and pass 1 (translucent).
	chunksUpdated++;
	if (!s_pspInc.stagedPass0.empty() || !s_pspInc.stagedExtra0.empty())
	{
		pspBuildMergedOpaqueBuckets(s_pspInc.stagedPass0, pspOpaqueMerged, pspBucketFirst, pspBucketCount);
		pspOpaqueExtraMeshes = std::move(s_pspInc.stagedExtra0);
		pspPass0NeedsAlphaTest = s_pspInc.needsAlphaTest0;
		pspPass0HasNonLeafAlphaTest = s_pspInc.hasNonLeafAlphaTest0;
		_skipRenderPass[0] = (pspOpaqueMerged.empty() && pspOpaqueExtraMeshes.empty());
	}
	else
	{
		pspFreeMergedMesh(pspOpaqueMerged, pspBucketFirst, pspBucketCount);
		std::vector<TessellatorTextureMesh>().swap(pspOpaqueExtraMeshes);
		pspPass0NeedsAlphaTest = false;
		pspPass0HasNonLeafAlphaTest = false;
		_skipRenderPass[0] = true;
	}

	if (!s_pspInc.stagedPass1.empty() || !s_pspInc.stagedExtra1.empty())
	{
		renderBeginDisplayList(glRenderList + 1);
		renderBindTexture(ConnectedTextures::getTerrainTextureId());
		renderPushMatrix();
		renderTranslate(static_cast<float>(posXClip), static_cast<float>(posYClip), static_cast<float>(posZClip));
		if (!s_pspInc.stagedPass1.empty())
			(void)renderDrawCaptured(s_pspInc.stagedPass1);
		for (const TessellatorTextureMesh &group : s_pspInc.stagedExtra1)
		{
			renderBindTexture(group.textureId);
			(void)renderDrawCaptured(group.mesh);
		}
		if (!s_pspInc.stagedExtra1.empty())
			renderBindTexture(ConnectedTextures::getTerrainTextureId());
		renderPopMatrix();
		renderEndDisplayList();
		_skipRenderPass[1] = false;
	}
	else
	{
		_skipRenderPass[1] = true;
	}

	for (TileEntity *te : s_pspInc.rebuiltTileEntities)
	{
		if (std::find(tileEntityRenderers.begin(), tileEntityRenderers.end(), te) == tileEntityRenderers.end())
			pushUniqueTileEntityRef(tileEntities, te);
	}
	for (TileEntity *te : tileEntityRenderers)
	{
		if (std::find(s_pspInc.rebuiltTileEntities.begin(), s_pspInc.rebuiltTileEntities.end(), te) == s_pspInc.rebuiltTileEntities.end())
			eraseAllTileEntityRefs(tileEntities, te);
	}
	tileEntityRenderers = std::move(s_pspInc.rebuiltTileEntities);

	pspComputeSectionConnectivity(s_pspInc.openGrid, s_pspInc.openCount, pspSectionConn);
	{
		// Build conservative 2x2x2 opaque occluder boxes for PspDepthOcclusion.
		// openGrid index: (lx << 8) | (lz << 4) | ly, 0 = opaque full cube.
		// PspDepthOcclusion bit index: (ly << 8) | (lz << 4) | lx.
		std::uint64_t opaqueBits[64] = {};
		for (int ly = 0; ly < 16; ++ly)
		{
			for (int lz = 0; lz < 16; ++lz)
			{
				const int wordIdx = (ly << 2) | (lz >> 2);
				const int bitBase = (lz & 3) << 4;
				std::uint64_t rowMask = 0;
				for (int lx = 0; lx < 16; ++lx)
				{
					if (s_pspInc.openGrid[(lx << 8) | (lz << 4) | ly] == 0u)
						rowMask |= (std::uint64_t{1} << (bitBase + lx));
				}
				opaqueBits[wordIdx] |= rowMask;
			}
		}
		pspOccluderCount = static_cast<std::uint8_t>(PspDepthOcclusion::buildOccluders(opaqueBits, pspOccluders));
	}
	isChunkLit = Chunk::isLit;
	isInitialized = true;
	const bool rebuildAgain = s_pspInc.dirtyDuringBuild;
	s_pspInc.reset();
	needsUpdate = rebuildAgain;
	pspLastStepDidWork = true;
	return;
#else
#if PLATFORM_3DS
	// See terrainStepDidWork: one call meshes one whole section, and the
	// RenderGlobal budget wants to know whether this call produced a rebuild.
	terrainStepDidWork = false;
#endif

#if PLATFORM_PC
	updateOcclusionBox();
	isVisibleFromPosition = false;
#endif


	// Vanilla ChunkCache synchronously requested every source chunk. This port's
	// shared ChunkCache deliberately treats missing chunks as air for pathfinding,
	// so the desktop renderer must restore that loading contract explicitly. A
	// provider that cannot supply the chunk yet (for example multiplayer) leaves
	// this renderer dirty and it will retry after the real column is published.
	{
		const int_t ccx0 = JavaArithmetic::intShr(posX - 1, 4);
		const int_t ccx1 = JavaArithmetic::intShr(posX + sizeWidth + 1, 4);
		const int_t ccz0 = JavaArithmetic::intShr(posZ - 1, 4);
		const int_t ccz1 = JavaArithmetic::intShr(posZ + sizeDepth + 1, 4);
		for (int_t ccx = ccx0; ccx <= ccx1; ++ccx)
		{
			for (int_t ccz = ccz0; ccz <= ccz1; ++ccz)
			{
				if (!worldObj->chunkExists(ccx, ccz))
					worldObj->getChunkFromChunkCoords(ccx, ccz);
				if (!worldObj->chunkExists(ccx, ccz))
					return;
			}
		}
	}

	chunksUpdated++;

	int_t x0 = posX,             y0 = posY,              z0 = posZ;
	int_t x1 = posX + sizeWidth, y1 = posY + sizeHeight, z1 = posZ + sizeDepth;

#if PLATFORM_PSP
	// Empty-section early-out: skip ChunkCache allocation and 4096-block scan completely.
	{
		Chunk *centerChunk = worldObj->getChunkFromChunkCoords(JavaArithmetic::intShr(x0, 4), JavaArithmetic::intShr(z0, 4));
		if (centerChunk != nullptr && centerChunk->getAreLevelsEmpty(y0, y1 - 1))
		{
			pspFreeMergedMesh(pspOpaqueMerged, pspBucketFirst, pspBucketCount);
			std::vector<TessellatorTextureMesh>().swap(pspOpaqueExtraMeshes);
			for (TileEntity *te : tileEntityRenderers)
				eraseAllTileEntityRefs(tileEntities, te);
			tileEntityRenderers.clear();
			_skipRenderPass[0] = true;
			_skipRenderPass[1] = true;
			pspSectionConn.fill(0x3f);
			pspOccluderCount = 0;
			isChunkLit = false;
			isInitialized = true;
			needsUpdate = false;
			pspLastStepDidWork = true;
			return;
		}
	}
	static std::uint8_t s_pspOpenGrid[4096];
	int s_pspOpenCount = 0;
#endif


	
	std::vector<TessellatorTextureMesh> stagedExtraTextureMeshes[2];
	for (int_t k1 = 0; k1 < 2; k1++)
		_skipRenderPass[k1] = true;

	Chunk::isLit = false;

	// tileEntityRenderers still holds the old list here (reassigned at the end
	// of this function), so it doubles as the "old" side of the diff below —
	// no need to copy it into a set.
	std::vector<TileEntity *> rebuiltTileEntityRenderers;

	int_t margin = 1;
	ChunkCache chunkcache(worldObj, x0 - margin, y0 - margin, z0 - margin,
	                                x1 + margin, y1 + margin, z1 + margin);

	RenderBlocks renderblocks(&chunkcache);

	Tessellator *tessellator = &Tessellator::instance;

	for (int_t pass = 0; pass < 2; )
	{
		bool hasOtherPass = false;
		bool drewAnything = false;
		bool listOpen = false;

		for (int_t y = y0; y < y1; y++)
		{
			for (int_t z = z0; z < z1; z++)
			{
				for (int_t x = x0; x < x1; x++)
				{
					int_t id = chunkcache.getBlockId(x, y, z);
#if PLATFORM_PSP
					if (pass == 0)
					{
						const int lx = x - x0;
						const int ly = y - y0;
						const int lz = z - z0;
						const bool isOpen = (id <= 0) || !Block::opaqueCubeLookup[id & (Block::BLOCK_REGISTRY_SIZE - 1)];
						s_pspOpenGrid[(lx << 8) | (lz << 4) | ly] = isOpen ? 1u : 0u;
						s_pspOpenCount += isOpen ? 1 : 0;
					}
#endif
					if (id <= 0)
						continue;
					// X-Ray: skip every non-ore block, including tile entities.
					if (XRayMode::active() && !XRayMode::isVisibleBlock(id))
						continue;

					if (!listOpen)
					{
						listOpen = true;
#if PLATFORM_PSP
						if (pass == 0)
						{
							tessellator->startDrawingQuads();
							tessellator->setTranslationD(-(double)posX, -(double)posY, -(double)posZ);
						}
						else
						{
							renderBeginDisplayList(glRenderList + pass);
							renderBindTexture(ConnectedTextures::getTerrainTextureId());
							renderPushMatrix();
							renderTranslate((float)posXClip, (float)posYClip, (float)posZClip);
							tessellator->startDrawingQuads();
							tessellator->setTranslationD(-(double)posX, -(double)posY, -(double)posZ);
						}
#else
						renderBeginDisplayList(glRenderList + pass);
						renderBindTexture(ConnectedTextures::getTerrainTextureId());
						renderPushMatrix();
						renderTranslate((float)posXClip, (float)posYClip, (float)posZClip);
						float f = 1.000001f;
						renderTranslate(-(float)sizeDepth / 2.0f, -(float)sizeHeight / 2.0f, -(float)sizeDepth / 2.0f);
						renderScale(f, f, f);
						renderTranslate( (float)sizeDepth / 2.0f,  (float)sizeHeight / 2.0f,  (float)sizeDepth / 2.0f);
						tessellator->startDrawingQuads();
						tessellator->setTranslationD(-(double)posX, -(double)posY, -(double)posZ);
#endif
					}

					// Collect tile-entity special renderers on pass 0
					if (pass == 0 && Block::isBlockContainer[id])
					{
						TileEntity *te = chunkcache.getBlockTileEntity(x, y, z);
						if (te != nullptr && TileEntityRenderer::instance.hasSpecialRenderer(te) &&
							std::find(rebuiltTileEntityRenderers.begin(), rebuiltTileEntityRenderers.end(), te) == rebuiltTileEntityRenderers.end())
							rebuiltTileEntityRenderers.push_back(te);
					}

					Block *block = Block::blocksList[id];
					int_t blockPass = block->getRenderBlockPass();

					if (blockPass != pass)
					{
						hasOtherPass = true;
						continue;
					}

#if (PLATFORM_3DS || PLATFORM_PSP) && (PLATFORM_SKIP_ENCLOSED_OPAQUE_CUBES || PLATFORM_FAST_SIMPLE_CUBE_RENDER)
					// The consoles' terrain fast path on the shared mesher:
					// pass-0 opaque unit cubes with all six neighbours opaque
					// emit nothing at all; the rest emit only exposed faces.
					const bool simpleCube = pass == 0 && dsIsSimpleOpaqueCube(id);
					unsigned char exposedFaceMask = 0x3f;
					if (simpleCube)
					{
						exposedFaceMask = dsExposedCubeFaceMask(chunkcache, x, y, z);
#if PLATFORM_SKIP_ENCLOSED_OPAQUE_CUBES
						if (exposedFaceMask == 0)
							continue;
#endif
					}
#endif

#if (PLATFORM_3DS || PLATFORM_PSP) && PLATFORM_FAST_SIMPLE_CUBE_RENDER
					if (simpleCube)
						drewAnything |= renderblocks.renderSimpleOpaqueCube3ds(block, x, y, z, exposedFaceMask);
					else
						drewAnything |= renderblocks.renderBlockByRenderType(block, x, y, z);
#else
					drewAnything |= renderblocks.renderBlockByRenderType(block, x, y, z);
#endif
				}
			}
		}

		if (listOpen)
		{
#if PLATFORM_PSP
			if (pass == 0)
			{
				tessellator->captureTextureGroups(pspOpaqueExtraMeshes);
				static RenderCapturedMesh pspScratchMesh;
				pspScratchMesh.clear();
				(void)tessellator->capture(pspScratchMesh, false);
				pspBuildMergedOpaqueBuckets(pspScratchMesh, pspOpaqueMerged, pspBucketFirst, pspBucketCount);
				tessellator->setTranslationD(0.0, 0.0, 0.0);
			}
			else
#endif
			{
				tessellator->captureTextureGroups(stagedExtraTextureMeshes[pass]);
				tessellator->draw();
				for (const TessellatorTextureMesh &group : stagedExtraTextureMeshes[pass])
				{
					renderBindTexture(group.textureId);
					(void)renderDrawCaptured(group.mesh);
				}
				if (!stagedExtraTextureMeshes[pass].empty())
					renderBindTexture(ConnectedTextures::getTerrainTextureId());
				renderPopMatrix();
				renderEndDisplayList();
				tessellator->setTranslationD(0.0, 0.0, 0.0);
			}
		}
		else
		{
#if PLATFORM_PSP
			if (pass == 0)
			{
				pspFreeMergedMesh(pspOpaqueMerged, pspBucketFirst, pspBucketCount);
				std::vector<TessellatorTextureMesh>().swap(pspOpaqueExtraMeshes);
			}
#endif
			drewAnything = false;
		}

		if (drewAnything || !stagedExtraTextureMeshes[pass].empty()
#if PLATFORM_PSP
		    || (pass == 0 && !pspOpaqueExtraMeshes.empty())
#endif
		    )
		{
			_skipRenderPass[pass] = false;
		}

		if (!hasOtherPass)
			break;

		pass++;
	}


	// Propagate tile-entity changes to the global list (linear scans — see the
	// PS2 build path earlier in this file for why hash sets aren't worth it).
	// Added: in the rebuilt list but not the old one
	for (TileEntity *te : rebuiltTileEntityRenderers)
	{
		if (std::find(tileEntityRenderers.begin(), tileEntityRenderers.end(), te) == tileEntityRenderers.end())
			pushUniqueTileEntityRef(tileEntities, te);
	}
	// Removed: in the old list but not the rebuilt one
	for (TileEntity *te : tileEntityRenderers)
	{
		if (std::find(rebuiltTileEntityRenderers.begin(), rebuiltTileEntityRenderers.end(), te) == rebuiltTileEntityRenderers.end())
		{
			eraseAllTileEntityRefs(tileEntities, te);
		}
	}

#if PLATFORM_PSP
	pspComputeSectionConnectivity(s_pspOpenGrid, s_pspOpenCount, pspSectionConn);
	pspLastStepDidWork = true;
#endif
	isChunkLit  = Chunk::isLit;
	isInitialized = true;
	tileEntityRenderers = rebuiltTileEntityRenderers;
	needsUpdate = false;
#if PLATFORM_3DS
	terrainStepDidWork = true;
#endif
#endif // !PLATFORM_PSP
}
#endif

#if PLATFORM_3DS
bool WorldRenderer::isTerrainBuildInProgress() const
{
	// The shared path meshes a whole section inside the single updateRenderer()
	// call the budget makes; there is never a partial build in flight between
	// frames, so the staging/deferred-build guards in RenderGlobal's scheduler
	// simply never fire here.
	return false;
}

bool WorldRenderer::lastTerrainBuildStepDidWork() const
{
	return terrainStepDidWork;
}
#endif

void WorldRenderer::markDirty()
{
#if PLATFORM_PC_LEGACY
#if PC_LEGACY_COALESCE_MESH_REBUILDS
	if (pcLegacyBuildActive)
	{
		const int_t chunkX = JavaArithmetic::intShr(posX, 4);
		const int_t chunkZ = JavaArithmetic::intShr(posZ, 4);
		if (worldObj != nullptr && worldObj->isChunkPopulationPendingForRendering(chunkX, chunkZ))
			pcLegacyBuildDirtyDuringBuild = true;
		else
			pcLegacyResetBuildState();
	}
#else
	pcLegacyResetBuildState();
#endif
#endif
#ifdef PS2_PLATFORM
#if PLATFORM_COALESCE_MESH_REBUILDS
	if (ps2BuildActive)
	{
		const int_t chunkX = JavaArithmetic::intShr(posX, 4);
		const int_t chunkZ = JavaArithmetic::intShr(posZ, 4);
		if (worldObj != nullptr && worldObj->isChunkPopulationPendingForRendering(chunkX, chunkZ))
		{
			ps2BuildDirtyDuringBuild = true;
#ifdef PS2_OPTIMIZATION_VALIDATION
			Ps2OptimizationValidation::meshDirtyCoalesced();
#endif
		}
		else
		{
#ifdef PS2_OPTIMIZATION_VALIDATION
			Ps2OptimizationValidation::meshDirtyRestarted();
#endif
#if MC_LOG_LEVEL > 2
			platformProfileMeshReset(PlatformMeshResetReason::DirtyRestart);
#endif
			ps2ResetBuildState();
		}
	}
#else
#ifdef PS2_OPTIMIZATION_VALIDATION
	if (ps2BuildActive)
		Ps2OptimizationValidation::meshDirtyRestarted();
#endif
#if MC_LOG_LEVEL > 2
	if (ps2BuildActive)
		platformProfileMeshReset(PlatformMeshResetReason::DirtyRestart);
#endif
	ps2ResetBuildState();
#endif
#endif
#ifdef WII_PLATFORM
#if PLATFORM_COALESCE_MESH_REBUILDS
	if (wiiBuildActive)
	{
		const int_t chunkX = JavaArithmetic::intShr(posX, 4);
		const int_t chunkZ = JavaArithmetic::intShr(posZ, 4);
		if (worldObj != nullptr && worldObj->isChunkPopulationPendingForRendering(chunkX, chunkZ))
			wiiBuildDirtyDuringBuild = true;
		else
		{
			wiiResetBuildState();
			renderTerrainChunkHandlesClearStaging(terrainChunkHandles);
		}
	}
#else
	wiiResetBuildState();
	renderTerrainChunkHandlesClearStaging(terrainChunkHandles);
#endif
#endif
#if PLATFORM_PSP
	pspCancelIncrementalBuild();
#endif
	needsUpdate = true;
}

#if WII_PLATFORM || PS2_PLATFORM || PLATFORM_PC_LEGACY || PLATFORM_3DS || PLATFORM_PSP
void WorldRenderer::markDirtyFromLighting()
{
#if PLATFORM_COALESCE_MESH_REBUILDS
#if PLATFORM_PC_LEGACY
	if (pcLegacyBuildActive)
	{
		pcLegacyBuildDirtyDuringBuild = true;
		needsUpdate = true;
		return;
	}
#endif
#ifdef PS2_PLATFORM
	if (ps2BuildActive)
	{
		ps2BuildDirtyDuringBuild = true;
#ifdef PS2_OPTIMIZATION_VALIDATION
		Ps2OptimizationValidation::meshDirtyCoalesced();
#endif
		needsUpdate = true;
		return;
	}
#endif
#ifdef WII_PLATFORM
	if (wiiBuildActive)
	{
		wiiBuildDirtyDuringBuild = true;
		needsUpdate = true;
		return;
	}
#endif
#if PLATFORM_PSP
	if (s_pspInc.owner == this)
	{
		s_pspInc.dirtyDuringBuild = true;
		needsUpdate = true;
		return;
	}
#endif
#endif
	markDirty();
}
#endif

void WorldRenderer::setDontDraw()
{
	#if WII_PLATFORM || PS2_PLATFORM || PLATFORM_PC_LEGACY || PLATFORM_3DS || PLATFORM_PSP
	// Whatever edit marked this renderer urgent was at its old position.
	urgentRebuild = false;
	#endif
#if PLATFORM_PSP
	pspCancelIncrementalBuild();
	pspFreeMergedMesh(pspOpaqueMerged, pspBucketFirst, pspBucketCount);
	std::vector<TessellatorTextureMesh>().swap(pspOpaqueExtraMeshes);
	pspPass0NeedsAlphaTest = false;
	pspPass0HasNonLeafAlphaTest = false;
	pspOccluderCount = 0;
	if (glRenderList >= 0)
	{
		renderBeginDisplayList(glRenderList + 1);
		renderEndDisplayList();
	}
	pspSectionConn.fill(0x3f);
	pspCpuVisible = true;
#endif
#if PLATFORM_PC_LEGACY
	pcLegacyResetBuildState();
	for (int_t face = 0; face < 6; ++face)
		pcLegacyPublishedVisibility[face] = 0x3f;
	pcLegacyCpuVisible = true;
#endif
	removeTileEntityRenderersFromGlobalList();
#ifdef WII_PLATFORM
	// A renderer is about to be recycled for another world position. Keeping its
	// old, now invisible lists until the replacement can be built creates a
	// deadlock at the GX cap: no new list fits because stale lists own the cache,
	// yet no stale list is released because rebuilding is blocked. Release the
	// commands now while retaining the IDs for this renderer.
	releaseDisplayListsForCache();
	wiiResetBuildState();
	renderTerrainChunkHandlesClearStaging(terrainChunkHandles);
#else
	_skipRenderPass[0] = true;
	_skipRenderPass[1] = true;
#endif
#ifdef PS2_PLATFORM
	// clear(), NOT a swap-to-empty.
	//
	// This runs from setPosition(), i.e. every time the sliding renderer window
	// re-targets a section. On the 5x3x5 grid a horizontal chunk crossing can
	// recycle one 5x3 renderer plane at once.
	// Releasing the storage there and letting the rebuild grow it back by
	// doubling emitted a continuous stream of odd tens-of-KB malloc/free pairs,
	// which is the fragmentation this was supposed to avoid: measured
	// 2026-07-27, mallocFree sat at a steady ~4.5MB of free-but-unusable blocks
	// while the arena kept sbrk'ing (heap 0x01cd1000 -> 0x01f9b000) until
	// `free` hit 0 and the game hit Out of memory -- with mallocUsed itself only
	// up ~2MB over the same window. The memory was there; it was in the wrong
	// shaped holes.
	//
	// Normal capacities remain reusable because each slot keeps its vertical
	// band across repositions. Only an unusually large high-water allocation is
	// released here; that prevents one dense section from permanently inflating
	// the 75-renderer grid without returning to per-rebuild shrink/copy churn.
	// detachFromWorld() still releases every remaining allocation.
	// The staging pair is not cleared here: ps2ResetBuildState() below hands it
	// back to the pool, which empties it. Retention applies to the live buffers
	// this renderer owns, never to borrowed ones.
	for (int_t p = 0; p < 2; ++p)
	{
		const size_t retainedBytes = ps2RawBuffer[p].capacity() * sizeof(int_t);
		if (retainedBytes > PS2_MAX_RETAINED_RAW_MESH_BYTES)
			std::vector<int_t>().swap(ps2RawBuffer[p]);
		else
			ps2RawBuffer[p].clear();
	}

	if (renderTerrainCacheRamBytes(ps2TerrainCache) > PS2_MAX_RETAINED_PACKED_MESH_BYTES)
		renderTerrainCacheRelease(ps2TerrainCache);
	else
		renderTerrainCacheReset(ps2TerrainCache);
	ps2VertexCount[0] = 0;
	ps2VertexCount[1] = 0;
	ps2MissingNeighbourMask = 0u;
	for (int_t face = 0; face < 6; ++face)
		ps2PublishedVisibility[face] = 0x3f;
	ps2CpuVisible = true;
	// The face ranges describe a mesh that no longer exists. Leaving them valid
	// would let a repositioned renderer index into the next build's buffer with
	// the previous section's offsets.
#if MC_LOG_LEVEL > 2
	if (ps2BuildActive)
		platformProfileMeshReset(PlatformMeshResetReason::Recycle);
#endif
	ps2ResetBuildState();
#endif
	isInFrustum = false;
#if PLATFORM_PC || PLATFORM_PS2
	isFullyInFrustum = false;
#endif
#if PLATFORM_PC || PLATFORM_3DS
	isVisibleFromPosition = false;
#endif
	isInitialized = false;
}

void WorldRenderer::detachFromWorld()
{
	setDontDraw();
#ifdef PS2_PLATFORM
	// Leaving the world for good. setDontDraw() deliberately keeps the mesh
	// storage so a repositioned renderer can reuse it; here there is nothing
	// left to reuse it for, so hand it back. The staging pair was already
	// returned to the pool by setDontDraw()'s ps2ResetBuildState().
	std::vector<int_t>().swap(ps2RawBuffer[0]);
	std::vector<int_t>().swap(ps2RawBuffer[1]);
	renderTerrainCacheRelease(ps2TerrainCache);
#endif
	worldObj = nullptr;
}

#if PLATFORM_PC || PLATFORM_3DS
void WorldRenderer::callOcclusionQueryList()
{
	renderCallDisplayList(glRenderList + 2);
}
#endif

#if PLATFORM_PC || PLATFORM_PSP
int_t WorldRenderer::getGLCallListForPass(int_t pass)
{
	if (!isInFrustum)
		return -1;
	if (!_skipRenderPass[pass])
		return glRenderList + pass;
	return -1;
}
#endif


bool WorldRenderer::skipAllRenderPasses()
{
	if (!isInitialized)
		return false;
	return _skipRenderPass[0] && _skipRenderPass[1];
}

bool WorldRenderer::skipRenderPass(int_t pass)
{
	if (pass < 0 || pass > 1)
		return true;
	return _skipRenderPass[pass];
}

// Narrow first, subtract second. The result only ever ranks renderers (the
// EntitySorter comparator, the mesh-budget sort) or meets a 256.0f threshold,
// and it is already returned as a float, so the double subtraction bought
// nothing -- while costing three libgcc calls per axis on a CPU with no double
// FPU, several hundred times per frame from inside a sort comparator.

float WorldRenderer::distanceToEntitySquared(Entity *entity)
{
	if (entity == nullptr)
		return 0.0f;
	float dx = (float)entity->posX - (float)posXPlus;
	float dy = (float)entity->posY - (float)posYPlus;
	float dz = (float)entity->posZ - (float)posZPlus;
	return dx * dx + dy * dy + dz * dz;
}

#if PLATFORM_PSP
void WorldRenderer::pspEvictDisplayLists()
{
	pspCancelIncrementalBuild();
	if (glRenderList > 0)
	{
		renderBeginDisplayList(glRenderList);
		renderEndDisplayList();
		renderBeginDisplayList(glRenderList + 1);
		renderEndDisplayList();
	}
	_skipRenderPass[0] = true;
	_skipRenderPass[1] = true;
	isInitialized = false;
	markDirty();
}
#endif
