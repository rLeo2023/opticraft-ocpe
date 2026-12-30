# psp.cmake - PlayStation Portable (Allegrex) build branch for OptiCraft.
cmake_minimum_required(VERSION 3.21)

include(${CMAKE_SOURCE_DIR}/cmake/SourceSelection.cmake)

set(MC_LOG_LEVEL "0" CACHE STRING "Unified diagnostic verbosity: 0=off, 1=info, 2=debug, 3=trace")
set_property(CACHE MC_LOG_LEVEL PROPERTY STRINGS 0 1 2 3)

# SDK roots
if(NOT DEFINED PSPDEV)
    if(DEFINED ENV{PSPDEV})
        set(PSPDEV "$ENV{PSPDEV}")
    else()
        set(PSPDEV "/usr/local/pspdev")
    endif()
endif()

message(STATUS "PSP build: PSPDEV=${PSPDEV}")

# Enable ccache for fast compilation if available
find_program(CCACHE_PROGRAM ccache)
if(CCACHE_PROGRAM)
    message(STATUS "PSP build: Using ccache: ${CCACHE_PROGRAM}")
    set(CMAKE_C_COMPILER_LAUNCHER "${CCACHE_PROGRAM}")
    set(CMAKE_CXX_COMPILER_LAUNCHER "${CCACHE_PROGRAM}")
endif()

# Collect common and PSP platform sources recursively
mcbeta_collect_platform_sources(PSP_SOURCES psp)
mcbeta_exclude_remote_stats_sources(PSP_SOURCES)

# Minizip sources
set(PSP_MINIZIP_SOURCES
    "${CMAKE_SOURCE_DIR}/external/zlib/contrib/minizip/ioapi.c"
    "${CMAKE_SOURCE_DIR}/external/zlib/contrib/minizip/unzip.c"
)
list(APPEND PSP_SOURCES ${PSP_MINIZIP_SOURCES})
set_source_files_properties(${PSP_MINIZIP_SOURCES}
    PROPERTIES COMPILE_DEFINITIONS USE_FILE32API
)

# Platform backends
mcbeta_select_platform_backends(PSP_SOURCES PSP PSP PSP)

# Exclude unused network code
mcbeta_exclude_sources(PSP_SOURCES "[/\\]java[/\\]JavaNetwork\\.cpp$")

list(APPEND PSP_SOURCES "${CMAKE_SOURCE_DIR}/src/ps2/world/Ps2EntityPointerIndex.cpp" "${CMAKE_SOURCE_DIR}/src/ps2/render/Ps2BlockRenderInfo.cpp")

# Target executable
add_executable(OptiCraft ${PSP_SOURCES})

set_target_properties(OptiCraft PROPERTIES
    SUFFIX ".elf"
    CXX_STANDARD 17
    CXX_STANDARD_REQUIRED YES
    CXX_EXTENSIONS NO
)
if(CCACHE_PROGRAM)
    set_target_properties(OptiCraft PROPERTIES
        C_COMPILER_LAUNCHER "${CCACHE_PROGRAM}"
        CXX_COMPILER_LAUNCHER "${CCACHE_PROGRAM}"
    )
endif()

target_include_directories(OptiCraft PRIVATE
    "${CMAKE_SOURCE_DIR}/src"
    "${CMAKE_SOURCE_DIR}/src/pc"
    "${CMAKE_SOURCE_DIR}/src/psp"
    "${CMAKE_SOURCE_DIR}/src/net/minecraft/src"
    "${CMAKE_SOURCE_DIR}/src/mods"
    "${PSPDEV}/psp/include"
    "${PSPDEV}/psp/sdk/include"
    "${CMAKE_SOURCE_DIR}/external/stb"
    "${CMAKE_SOURCE_DIR}/external/miniaudio"
    "${CMAKE_SOURCE_DIR}/external/zlib/contrib/minizip"
)

target_compile_definitions(OptiCraft PRIVATE
    PSP=1
    __PSP__=1
    PSP_PLATFORM=1
    PLATFORM_PSP=1
    _PSP_FW_VERSION=600
    MC_LOG_LEVEL=${MC_LOG_LEVEL}
)

# Global -Os keeps .text compact (critical for 16 KB L1 I-cache and 32/64 MB RAM)
target_compile_options(OptiCraft PRIVATE
    -Os
    -pipe
    -ffunction-sections
    -fdata-sections
    $<$<COMPILE_LANGUAGE:CXX>:-frtti>
    -fsingle-precision-constant
    -fno-math-errno
    -fno-trapping-math
)

# Hot-path files compiled with -O2 -fomit-frame-pointer for maximum FPS
set(PSP_HOT_PATH_SOURCES
    "${CMAKE_SOURCE_DIR}/src/net/minecraft/src/WorldRenderer.cpp"
    "${CMAKE_SOURCE_DIR}/src/net/minecraft/src/RenderGlobal.cpp"
    "${CMAKE_SOURCE_DIR}/src/net/minecraft/src/RenderBlocks.cpp"
    "${CMAKE_SOURCE_DIR}/src/net/minecraft/src/RenderBlocks125.cpp"
    "${CMAKE_SOURCE_DIR}/src/net/minecraft/src/Tessellator.cpp"
    "${CMAKE_SOURCE_DIR}/src/net/minecraft/src/Chunk.cpp"
    "${CMAKE_SOURCE_DIR}/src/net/minecraft/src/ChunkCache.cpp"
    "${CMAKE_SOURCE_DIR}/src/net/minecraft/src/ChunkProviderGenerateLite.cpp"
    "${CMAKE_SOURCE_DIR}/src/net/minecraft/src/ExtendedBlockStorage.cpp"
    "${CMAKE_SOURCE_DIR}/src/net/minecraft/src/World.cpp"
    "${CMAKE_SOURCE_DIR}/src/net/minecraft/src/Entity.cpp"
    "${CMAKE_SOURCE_DIR}/src/net/minecraft/src/EntityLiving.cpp"
    "${CMAKE_SOURCE_DIR}/src/net/minecraft/src/EntityRenderer.cpp"
    "${CMAKE_SOURCE_DIR}/src/net/minecraft/src/Block.cpp"
    "${CMAKE_SOURCE_DIR}/src/net/minecraft/src/Frustrum.cpp"
    "${CMAKE_SOURCE_DIR}/src/net/minecraft/src/ClippingHelper.cpp"
    "${CMAKE_SOURCE_DIR}/src/net/minecraft/src/ClippingHelperImpl.cpp"
    "${CMAKE_SOURCE_DIR}/src/net/minecraft/src/MathHelper.cpp"
    "${CMAKE_SOURCE_DIR}/src/net/minecraft/src/NoiseGeneratorPerlin.cpp"
    "${CMAKE_SOURCE_DIR}/src/net/minecraft/src/NoiseGeneratorOctaves.cpp"
    "${CMAKE_SOURCE_DIR}/src/platform/RenderAPI_PSP.cpp"
    "${CMAKE_SOURCE_DIR}/src/psp/render/PspDepthOcclusion.cpp"
    "${CMAKE_SOURCE_DIR}/src/ps2/world/Ps2EntityPointerIndex.cpp"
    "${CMAKE_SOURCE_DIR}/src/ps2/render/Ps2BlockRenderInfo.cpp"
    "${CMAKE_SOURCE_DIR}/src/psp/world/PspBreezeTerrain.cpp"
    "${CMAKE_SOURCE_DIR}/src/psp/minecraft/RenderList_psp.cpp"
    "${CMAKE_SOURCE_DIR}/src/platform/audio/SoundManager_PSP.cpp"
    "${CMAKE_SOURCE_DIR}/src/net/minecraft/src/ChunkProvider.cpp"
    "${CMAKE_SOURCE_DIR}/src/net/minecraft/src/ChunkProviderGenerate.cpp"
    "${CMAKE_SOURCE_DIR}/src/net/minecraft/src/ChunkProviderGenerateDecorateLocal.cpp"
    "${CMAKE_SOURCE_DIR}/src/net/minecraft/src/ChunkProviderGeneratePopulateIncremental.cpp"
    "${CMAKE_SOURCE_DIR}/src/net/minecraft/src/GuiIngame.cpp"
    "${CMAKE_SOURCE_DIR}/src/net/minecraft/src/FontRenderer.cpp"
    "${CMAKE_SOURCE_DIR}/src/net/minecraft/src/RenderEngine.cpp"
    "${CMAKE_SOURCE_DIR}/src/net/minecraft/src/EntityPlayer.cpp"
    "${CMAKE_SOURCE_DIR}/src/net/minecraft/src/EntityPlayerSP.cpp"
    "${CMAKE_SOURCE_DIR}/src/net/minecraft/src/RenderItem.cpp"
    "${CMAKE_SOURCE_DIR}/src/net/minecraft/src/ItemRenderer.cpp"
    "${CMAKE_SOURCE_DIR}/src/net/minecraft/src/ModelRenderer.cpp"
    "${CMAKE_SOURCE_DIR}/src/net/minecraft/src/ModelBox.cpp"
    "${CMAKE_SOURCE_DIR}/src/net/minecraft/src/RegionFile.cpp"
    "${CMAKE_SOURCE_DIR}/src/net/minecraft/src/RegionFileCache.cpp"
    "${CMAKE_SOURCE_DIR}/src/net/minecraft/src/AnvilChunkLoader.cpp"
    "${CMAKE_SOURCE_DIR}/src/net/minecraft/src/CompressedStreamTools.cpp"
    "${CMAKE_SOURCE_DIR}/src/net/minecraft/src/NBTTagCompound.cpp"
    "${CMAKE_SOURCE_DIR}/src/net/minecraft/src/Vec3D.cpp"
    "${CMAKE_SOURCE_DIR}/src/net/minecraft/src/AxisAlignedBB.cpp"
    "${CMAKE_SOURCE_DIR}/src/net/minecraft/src/WorldChunkManagerFast.cpp"
    "${CMAKE_SOURCE_DIR}/src/net/minecraft/src/RenderManager.cpp"
    "${CMAKE_SOURCE_DIR}/src/net/minecraft/src/RenderLiving.cpp"
    "${CMAKE_SOURCE_DIR}/src/net/minecraft/src/ModelBiped.cpp"
    "${CMAKE_SOURCE_DIR}/src/net/minecraft/src/EntityMob.cpp"
    "${CMAKE_SOURCE_DIR}/src/net/minecraft/src/EffectRenderer.cpp"
    "${CMAKE_SOURCE_DIR}/src/net/minecraft/src/TileEntityRenderer.cpp"
    "${CMAKE_SOURCE_DIR}/src/net/minecraft/src/Render.cpp"
    "${CMAKE_SOURCE_DIR}/src/net/minecraft/src/ModelBase.cpp"
)
set_source_files_properties(${PSP_HOT_PATH_SOURCES}
    PROPERTIES COMPILE_OPTIONS "-O2;-fomit-frame-pointer;-fno-trapping-math;-ffinite-math-only;-fno-signed-zeros"
)
set_source_files_properties(
    "${CMAKE_SOURCE_DIR}/src/net/minecraft/src/NoiseGeneratorPerlin.cpp"
    "${CMAKE_SOURCE_DIR}/src/net/minecraft/src/NoiseGeneratorOctaves.cpp"
    "${CMAKE_SOURCE_DIR}/src/psp/render/PspDepthOcclusion.cpp"
    "${CMAKE_SOURCE_DIR}/src/net/minecraft/src/MathHelper.cpp"
    "${CMAKE_SOURCE_DIR}/src/net/minecraft/src/Tessellator.cpp"
    "${CMAKE_SOURCE_DIR}/src/net/minecraft/src/ChunkCache.cpp"
    "${CMAKE_SOURCE_DIR}/src/net/minecraft/src/WorldRenderer.cpp"
    "${CMAKE_SOURCE_DIR}/src/net/minecraft/src/ClippingHelper.cpp"
    "${CMAKE_SOURCE_DIR}/src/net/minecraft/src/RenderBlocks.cpp"
    "${CMAKE_SOURCE_DIR}/src/net/minecraft/src/ExtendedBlockStorage.cpp"
    "${CMAKE_SOURCE_DIR}/src/net/minecraft/src/Chunk.cpp"
    "${CMAKE_SOURCE_DIR}/src/net/minecraft/src/Frustrum.cpp"
    "${CMAKE_SOURCE_DIR}/src/net/minecraft/src/Vec3D.cpp"
    "${CMAKE_SOURCE_DIR}/src/net/minecraft/src/AxisAlignedBB.cpp"
    "${CMAKE_SOURCE_DIR}/src/net/minecraft/src/WorldChunkManagerFast.cpp"
    "${CMAKE_SOURCE_DIR}/src/psp/world/PspBreezeTerrain.cpp"
    PROPERTIES COMPILE_OPTIONS "-O3;-funroll-loops;-fomit-frame-pointer;-fno-trapping-math;-ffinite-math-only;-fno-signed-zeros"
)

# Media Engine (MIST) offload TU: pure C, no VFPU, no PIC, small-data disabled (-G0).
# -fno-tree-loop-distribute-patterns stops GCC from turning zeroing loops into memset() calls.
set_source_files_properties("${CMAKE_SOURCE_DIR}/src/psp/system/PspMeOffload.c"
    PROPERTIES COMPILE_OPTIONS "-O2;-G0;-fno-pic;-fno-tree-loop-distribute-patterns;-fsingle-precision-constant;-fno-math-errno;-fno-trapping-math"
)
set_source_files_properties("${CMAKE_SOURCE_DIR}/src/psp/system/PspMeZlib.c"
    PROPERTIES COMPILE_OPTIONS "-O2;-G0;-fno-pic;-fno-tree-loop-distribute-patterns;-fsingle-precision-constant;-fno-math-errno;-fno-trapping-math"
)
set_source_files_properties("${CMAKE_SOURCE_DIR}/src/psp/system/PspMeKcall.c"
    PROPERTIES COMPILE_OPTIONS "-O2;-G0;-fno-pic;-fno-math-errno;-fno-trapping-math"
)

target_link_directories(OptiCraft PRIVATE
    "${PSPDEV}/psp/lib"
    "${PSPDEV}/psp/sdk/lib"
)

# Note: SDL2main omitted intentionally so PspBootstrap.cpp owns PSP_MODULE_INFO,
# THREAD_ATTR_VFPU, PSP_HEAP_SIZE_KB(-1024), safe exit callback and Sleep/Resume.
target_link_libraries(OptiCraft PRIVATE
    -Wl,-zmax-page-size=128
    -Wl,--gc-sections
    me-core-mapper
    me-mist
    pspkubridge
    mbedtls
    mbedx509
    mbedcrypto
    atomic
    z
    m
    stdc++
    pspaudio
    pspvfpu
    pspdisplay
    pspgu
    pspge
    psphprm
    pspctrl
    psppower
    -Wl,-u,sceNetInetGetErrno
    -Wl,-u,sceNetInetInetNtop
    pspnet_inet
    pspnet_apctl
    pspnet_resolver
    pspnet
    psputility
)

# Generate relocatable PRX + MEMSIZE=1 EBOOT.PBP (unlocks full ~52 MB RAM on PSP-2000/3000/Go/Street
# while remaining safely compatible with 24 MB on PSP-1000).
include("${PSPDEV}/psp/share/CreatePBP.cmake")
create_pbp_file(
    TARGET OptiCraft
    TITLE "OptiCraft Portable Edition"
    ICON_PATH "${CMAKE_SOURCE_DIR}/src/psp/ICON0.png"
    BACKGROUND_PATH "${CMAKE_SOURCE_DIR}/src/psp/PIC1.png"
    BUILD_PRX
    MEMSIZE 1
)
