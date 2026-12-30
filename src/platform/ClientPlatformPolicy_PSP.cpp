#include "platform/ClientPlatformPolicy.h"

#ifdef PSP_PLATFORM

#include "net/minecraft/src/GameSettings.h"
#include "net/minecraft/src/RenderEngine.h"
#include "net/minecraft/src/legacy/LegacyUiTexture.h"
#include "net/minecraft/src/NewFeatures.h"
#include "platform/Log.h"
#include "platform/Resources.h"
#include "psp/system/PspBootstrap.h"
#include "net/minecraft/src/ExtendedBlockStorage.h"
#include "platform/RenderAPI.h"

namespace ClientPlatformPolicy
{
int initialWidth()
{
    return 480;
}

int initialHeight()
{
    return 272;
}

std::string minecraftDirectory()
{
    return PlatformResources::baseDir();
}

std::vector<std::string> storageRoots()
{
    const std::string base = PlatformResources::baseDir();
    return {base, "ms0:/PSP/GAME/OptiCraft", "ms0:/", "ef0:/"};
}

bool saveConverterUsesSavesSubdirectory()
{
    return false;
}

void applyGameSettingsDefaults(GameSettings* settings)
{
    // Defaults are applied once inside GameSettingsBackend_PSP.cpp
    // (pspDefaultsV2..V6) so user edits saved in options.txt always persist
    // across restarts instead of being overwritten on every boot.
    (void)settings;
}

void preloadStartupTextures(RenderEngine* renderEngine)
{
    (void)renderEngine;
}

void releaseWorldEntryAssets(RenderEngine* renderEngine)
{
    if (renderEngine == nullptr)
        return;

    for (int face = 0; face < 6; ++face)
        renderEngine->releaseTexture(
            "/title/bg/panorama" + std::to_string(face) + ".png");
    renderEngine->releaseTexture("/legacy/panorama.png");
    renderEngine->releaseTexture("/legacy/panorama-night.png");
    renderEngine->releaseTexture("/legacy/title.png");
    renderEngine->releaseTexture("/legacy/title_ps2.png");
    renderEngine->releaseTexture("/legacy/logo1.png");
    renderEngine->releaseTexture("/legacy/logo2.png");
    renderEngine->releaseTexture("/title/mclogo.png");
    renderEngine->releaseTexture("/title/mojang.png");
    renderEngine->releaseTexture("/title/black.png");
    renderEngine->releaseTexture("/legacy/scroll_down.png");
    renderEngine->releaseTexture("/legacy/tick.png");
    renderEngine->releaseTexture("/legacy/tickbox.png");
    renderEngine->releaseTexture("/legacy/tickbox_hovered.png");
    LegacyUiTexture::releaseWithPrefix(renderEngine, "/legacy/");
    renderEngine->releaseTexturesWithPrefix("/legacy/");
    renderEngine->releaseTexturesWithPrefix("/title/");
    renderEngine->releaseTexturesWithPrefix("/gui/newmainmenu/");
    if (NewFeatures::available() && !NewFeatures::enabledForCurrentWorld())
        NewFeatures::releaseTextures(renderEngine);

    renderEngine->clearDecodedTextureCache();
    renderPspPurgeVboPool();
}

void releaseWorldExitAssets(RenderEngine* renderEngine)
{
    if (renderEngine == nullptr)
        return;

    LegacyUiTexture::releaseWithPrefix(renderEngine, "/legacy/");
    static const char* const kPrefixes[] = {
        "/mob/", "/armor/", "/item/", "/environment/", "/art/", "/misc/",
        "/skins/", "/legacy/"
    };
    for (const char* prefix : kPrefixes)
        renderEngine->releaseTexturesWithPrefix(prefix);

    static const char* const kScreens[] = {
        "/gui/allitems.png", "/gui/container.png", "/gui/crafting.png",
        "/gui/inventory.png", "/gui/furnace.png", "/gui/enchant.png",
        "/gui/alchemy.png", "/gui/trap.png", "/gui/particles.png",
        "/gui/slot.png", "/gui/gui.png", "/particles.png"
    };
    for (const char* path : kScreens)
        renderEngine->releaseTexture(path);

    if (NewFeatures::available())
        NewFeatures::releaseTextures(renderEngine);
    renderEngine->clearDecodedTextureCache();
    ExtendedBlockStorage::purgePool();
}


int panoramaSampleGrid()
{
    return 8;
}

void shutdownFlush()
{
    // Nothing to drain on the PSP: the teardown returns through main_psp.cpp.
}

void shutdownFinalize()
{
    // PLATFORM_EXIT_PROCESS_ON_SHUTDOWN is 0 here, so the shutdown returns
    // to main_psp.cpp instead of exiting -- this only exists to keep the
    // one-policy-symbol-per-platform contract.
}

void reportCrash(const std::string& description)
{
    MC_LOG_ERROR("crash", "[PSP Crash] %s\n", description.c_str());
}

} // namespace ClientPlatformPolicy

#endif // PSP_PLATFORM
