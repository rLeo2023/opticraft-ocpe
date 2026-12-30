#include "platform/GameSettingsBackend.h"

#ifdef PSP_PLATFORM

#include <algorithm>
#include <ostream>
#include <unordered_set>

#include "lwjgl/Keyboard.h"
#include "net/minecraft/src/GameSettings.h"
#include "net/minecraft/src/KeyBinding.h"
#include "platform/PlatformTuning.h"
#include "platform/world/ViewDistancePolicy.h"
#include "platform/RenderAPI.h"
#include "psp/system/PspBootstrap.h"

namespace
{
bool s_pspDefaultsV2Seen = false;
bool s_pspDefaultsV3Seen = false;
bool s_pspDefaultsV4Seen = false;
bool s_pspDefaultsV5Seen = false;
bool s_pspDefaultsV6Seen = false;
bool s_pspDefaultsV7Seen = false;
bool s_pspDefaultsV8Seen = false;
bool s_pspDefaultsV9Seen = false;
bool s_pspLock30Fps = false;

void migrateKey(KeyBinding* binding, int_t fallback)
{
    if (binding != nullptr && binding->keyCode < 0)
        binding->keyCode = fallback;
}

// Keep the PS2-style fine render-distance ladder semantics where possible.
// PSP has 64MB on 2000/3000 models, so we keep the same mapping logic as PS2
// and let ViewDistancePolicy/tuning clamp to safe values for this platform.
constexpr int_t PSP_MIRROR_TINY = 3;
constexpr int_t PSP_MIRROR_SHORT = 2;
constexpr int_t PSP_MIRROR_NORMAL = 1;

int_t pspFineForMirror(int_t renderDistance)
{
    if (renderDistance < PSP_MIRROR_NORMAL)
        renderDistance = PSP_MIRROR_NORMAL;
    if (renderDistance > PSP_MIRROR_TINY)
        renderDistance = PSP_MIRROR_TINY;
    return platformViewDistanceClampFine(32 << (3 - renderDistance));
}

int_t pspMirrorForFine(int_t fineBlocks)
{
    const int_t fine = platformViewDistanceClampFine(fineBlocks);
    if (fine <= 32)
        return PSP_MIRROR_TINY;
    if (fine <= 64)
        return PSP_MIRROR_SHORT;
    return PSP_MIRROR_NORMAL;
}
}

void platformGameSettingsApplyLegacyCrafting(GameSettings& settings)
{
    // PSP uses button->keyboard event mapping in PspPadState; keep defaults
    // aligned with PS2's console behavior where applicable.
    (void)settings;
}

void platformGameSettingsInitialize(GameSettings& settings)
{
    // These are virtual keyboard codes emitted by the PSP input layer.
    settings.keyBindForward->keyCode = lwjgl::Keyboard::KEY_UP;
    settings.keyBindLeft->keyCode = lwjgl::Keyboard::KEY_LEFT;
    settings.keyBindBack->keyCode = lwjgl::Keyboard::KEY_DOWN;
    settings.keyBindRight->keyCode = lwjgl::Keyboard::KEY_RIGHT;
    settings.keyBindJump->keyCode = lwjgl::Keyboard::KEY_SPACE;
    settings.keyBindSneak->keyCode = lwjgl::Keyboard::KEY_LSHIFT;
    settings.toggleShift = true;
    platformGameSettingsApplyLegacyCrafting(settings);
}

void platformGameSettingsResetControlBindings(GameSettings& settings)
{
    platformGameSettingsInitialize(settings);
}

int_t platformGameSettingsDefaultChunkUpdates()
{
    return (int_t)PLATFORM_MAX_RENDERER_UPDATES_PER_FRAME;
}

int_t platformGameSettingsDefaultConnectedTextures()
{
    return 0;
}

int_t platformGameSettingsCycleRenderDistance(int_t current, int_t delta)
{
    const int_t step = platformViewDistanceFineStepBlocks();
    const int_t fine = pspFineForMirror(current);
    return pspMirrorForFine(fine - delta * step);
}

int_t platformGameSettingsClampRenderDistance(int_t value)
{
    return pspMirrorForFine(pspFineForMirror(value));
}

int_t platformGameSettingsClampFineRenderDistance(int_t value)
{
    return platformViewDistanceClampFine(value);
}

void platformGameSettingsUpdateRenderDistanceFromFine(int_t fineDistance, int_t& renderDistance)
{
    renderDistance = pspMirrorForFine(fineDistance);
}

bool platformGameSettingsAnaglyphValue(bool, bool requested)
{
    return requested;
}

bool platformGameSettingsLoadOption(GameSettings& settings, const std::string& key, const std::string& value)
{
    if (key == "pspDefaultsV2")
    {
        s_pspDefaultsV2Seen = (value == "true");
        return true;
    }
    if (key == "pspDefaultsV3")
    {
        s_pspDefaultsV3Seen = (value == "true");
        return true;
    }
    if (key == "pspDefaultsV4")
    {
        s_pspDefaultsV4Seen = (value == "true");
        return true;
    }
    if (key == "pspDefaultsV5")
    {
        s_pspDefaultsV5Seen = (value == "true");
        return true;
    }
    if (key == "pspDefaultsV6")
    {
        s_pspDefaultsV6Seen = (value == "true");
        return true;
    }
    if (key == "pspDefaultsV7")
    {
        s_pspDefaultsV7Seen = (value == "true");
        return true;
    }
    if (key == "pspDefaultsV8")
    {
        s_pspDefaultsV8Seen = (value == "true");
        return true;
    }
    if (key == "pspDefaultsV9")
    {
        s_pspDefaultsV9Seen = (value == "true");
        return true;
    }
    if (key == "pspLock30Fps")
    {
        settings.pspLock30Fps = (value == "true");
        s_pspLock30Fps = settings.pspLock30Fps;
        return true;
    }
    return false;
}

void platformGameSettingsFinalizeLoad(GameSettings& settings)
{
    settings.ofChunkUpdates = std::max(settings.ofChunkUpdates, (int_t)PLATFORM_MAX_RENDERER_UPDATES_PER_FRAME);
    settings.pocketOptimizations = true; // Always enabled on PSP.
    // Only initialize PSP defaults once (V2..V6); user edits always persist afterwards.
    settings.ofSmoothFps = false;
    settings.limitFramerate = 0; // Avoid 40 FPS Power Saver sleep cap from options.txt
    if (!s_pspDefaultsV2Seen)
    {
        settings.autoJump = true;
        settings.legacyLook = true;
        s_pspDefaultsV2Seen = true;
    }
    if (!s_pspDefaultsV3Seen)
    {
        const bool slim = PspBootstrap::isSlimRam();
        settings.ofRenderDistanceFine = slim ? 48 : 32;
        settings.renderDistance = slim ? 2 : 3;
        s_pspDefaultsV3Seen = true;
    }
    if (!s_pspDefaultsV4Seen)
    {
        const bool slim = PspBootstrap::isSlimRam();
        settings.ofRenderDistanceFine = slim ? 64 : 32;
        settings.renderDistance = slim ? 1 : 3;
        s_pspDefaultsV4Seen = true;
    }
    if (!s_pspDefaultsV5Seen)
    {
        settings.ambientOcclusion = true;
        settings.ofAoLevel = 1.0f;
        settings.dynamicLights = true;
        s_pspDefaultsV5Seen = true;
    }
    if (!s_pspDefaultsV6Seen)
    {
        const bool slim = PspBootstrap::isSlimRam();
        settings.ofRenderDistanceFine = slim ? 48 : 32;
        settings.renderDistance = slim ? 2 : 3;
        settings.fancyGraphics = false;
        settings.ofAnimatedWater = 2;
        settings.ofAnimatedLava = 2;
        settings.ofAnimatedFire = false;
        settings.ofAnimatedPortal = false;
        settings.ofAnimatedRedstone = false;
        settings.ofAnimatedExplosion = false;
        settings.ofAnimatedFlame = false;
        settings.ofAnimatedSmoke = false;
        settings.advancedOpengl = false;
        settings.ofOcclusionFancy = false;
        settings.ofConnectedTextures = 0;
        settings.ofSmoothBiomes = false;
        settings.ofBetterGrass = 3;
        settings.ofCustomColors = false;
        settings.ofSwampColors = false;
        settings.toggleShift = true;
        s_pspDefaultsV6Seen = true;
    }
    if (!s_pspDefaultsV7Seen)
    {
        settings.guiScale = 0;
        s_pspDefaultsV7Seen = true;
    }
    if (!s_pspDefaultsV8Seen)
    {
        settings.ofRain = 1;
        settings.ofStars = true;
        s_pspDefaultsV8Seen = true;
    }
    if (!s_pspDefaultsV9Seen)
    {
        settings.ofFogOff = false;
        settings.ofFogStart = 0.4f;
        s_pspDefaultsV9Seen = true;
    }
    s_pspLock30Fps = settings.pspLock30Fps;
    renderPspSetLock30Fps(settings.pspLock30Fps);
    migrateKey(settings.keyBindForward, lwjgl::Keyboard::KEY_UP);
    migrateKey(settings.keyBindLeft, lwjgl::Keyboard::KEY_LEFT);
    migrateKey(settings.keyBindBack, lwjgl::Keyboard::KEY_DOWN);
    migrateKey(settings.keyBindRight, lwjgl::Keyboard::KEY_RIGHT);
    migrateKey(settings.keyBindJump, lwjgl::Keyboard::KEY_SPACE);
    migrateKey(settings.keyBindSneak, lwjgl::Keyboard::KEY_LSHIFT);
    platformGameSettingsApplyLegacyCrafting(settings);
}

void platformGameSettingsSyncControllerBindings(const GameSettings&) {}
void platformGameSettingsAddKnownKeys(std::unordered_set<std::string>& keys)
{
    keys.insert("pspDefaultsV2");
    keys.insert("pspDefaultsV3");
    keys.insert("pspDefaultsV4");
    keys.insert("pspDefaultsV5");
    keys.insert("pspDefaultsV6");
    keys.insert("pspDefaultsV7");
    keys.insert("pspDefaultsV8");
    keys.insert("pspDefaultsV9");
    keys.insert("pspLock30Fps");
}

void platformGameSettingsWriteOptions(const GameSettings& settings, std::ostream& out)
{
    s_pspLock30Fps = settings.pspLock30Fps;
    out << "pspDefaultsV2:true\n";
    out << "pspDefaultsV3:true\n";
    out << "pspDefaultsV4:true\n";
    out << "pspDefaultsV5:true\n";
    out << "pspDefaultsV6:true\n";
    out << "pspDefaultsV7:true\n";
    out << "pspDefaultsV8:true\n";
    out << "pspDefaultsV9:true\n";
    out << "pspLock30Fps:" << (settings.pspLock30Fps ? "true" : "false") << "\n";
}

#endif // PSP_PLATFORM
