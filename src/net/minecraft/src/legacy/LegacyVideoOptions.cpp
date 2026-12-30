#include "net/minecraft/src/UiStrings.h"
#include "LegacyVideoOptions.h"

#include "LegacyGuiButton.h"
#include "LegacyOptionCheckbox.h"
#include "LegacyOptionSlider.h"
#include "LegacyVideoOutputSlider.h"
#include "LegacyOptionState.h"
#include "LegacyOptionMetrics.h"
#include "LegacyMenuHints.h"
#include "net/minecraft/src/EnumOptions.h"
#include "net/minecraft/src/GameSettings.h"
#include "net/minecraft/src/GuiButton.h"
#include "net/minecraft/src/Minecraft.h"
#include "net/minecraft/src/SoundManager.h"
#include "net/minecraft/src/VideoResetUi.h"
#include "platform/PlatformConfig.h"
#include "platform/PlatformUserSettings.h"
#include "platform/RenderAPI.h"
#if PLATFORM_PS2
#include "GuiPs2TuningSettings.h"
#include "ps2/tuning/Ps2CoreTuning.h"
#endif

namespace
{
enum LegacyVideoButtonId
{
    BUTTON_RENDER_DISTANCE = 300,
    BUTTON_GRAPHICS = 301,
    BUTTON_SMOOTH_LIGHTING = 302,
    BUTTON_DYNAMIC_LIGHTS = 309,
    BUTTON_VIEW_BOBBING = 303,
    BUTTON_CLOUDS = 304,
    BUTTON_FOG = 305,
    BUTTON_BRIGHTNESS = 306,
    BUTTON_DEFLICKER = 307,
    BUTTON_POCKET_OPTIMIZATIONS = 308,
    // Performance Mode / Unlock FPS moved to the PS2 Tuning screen (their
    // only home now); ids 310/311 retired with them.
    BUTTON_PS2_TUNING = 312,
    BUTTON_VIDEO_OUTPUT = 313,
    BUTTON_LOCK_30FPS = 314,
    BUTTON_PSP_NEXT_PAGE = 315,
    BUTTON_PSP_PREV_PAGE = 316,
    BUTTON_RAIN_SNOW = 317,
    BUTTON_STARS = 318,
    BUTTON_DONE = 399
};

}

LegacyVideoOptions::LegacyVideoOptions(GuiScreen *parent, GameSettings *settingsValue,
    LegacyOptionsBackgroundMode backgroundModeValue)
    : LegacyOptionsScreen(parent, settingsValue, backgroundModeValue), pocketOptimizationsCheckbox(nullptr),
      graphicsCheckbox(nullptr), smoothLightingCheckbox(nullptr), dynamicLightsCheckbox(nullptr),
      viewBobbingCheckbox(nullptr), cloudsCheckbox(nullptr), fogCheckbox(nullptr),
      deflickerCheckbox(nullptr), lock30FpsCheckbox(nullptr),
#if PLATFORM_PSP
      rainSnowCheckbox(nullptr), starsCheckbox(nullptr), pspPage(0),
#endif
      videoResetFeedbackTicks(0)
{
}

void LegacyVideoOptions::updateScreen()
{
    LegacyOptionsScreen::updateScreen();
    if (mc == nullptr || mc->currentScreen != this)
        return;
    tickVideoResetShortcut(mc, settings, videoResetTracker, videoResetFeedbackTicks);
}

void LegacyVideoOptions::initGui()
{
#if PLATFORM_WII
    const int_t rowCount = 9;
#elif PLATFORM_PS2
    // Base rows + Video Output + shared bottom row (PS2 Tuning / Done).
    const int_t rowCount = 9;
#elif PLATFORM_PSP
    // Two compact pages on 480x272 so panels never overlap bottom hints.
    // Pocket Optimizations is always enabled on PSP and removed from the UI.
    const int_t rowCount = (pspPage == 0) ? 6 : 4;
#elif defined(CTR_PLATFORM)
    // Fancy Graphics is hidden on 3DS (it blacks the screen out), matching
    // the common GuiVideoSettings menu, and the Brightness slider with it:
    // the brightness table the slider writes never re-enters the mesh-baked
    // lighting. The Fog checkbox is back -- the PICA fog unit is wired now
    // -- so two rows fewer than the desktop layout.
    const int_t rowCount = 8;
#else
    const int_t rowCount = 10;
#endif
    configureLegacyLayout(rowCount, true, LegacyOptionsLayoutPreset::Wide);
    const int_t x = legacyLayout.contentX;
    const int_t w = legacyLayout.contentWidth;
    const int_t h = legacyLayout.rowHeight;
    int_t row = 0;

#if PLATFORM_PSP
    deflickerCheckbox = nullptr;
    if (pspPage == 0)
    {
        const int_t splitGap = 6;
        const int_t halfW = (w - splitGap) / 2;
        const int_t rightW = w - halfW - splitGap;

        pocketOptimizationsCheckbox = nullptr;
        graphicsCheckbox = nullptr;

        const int_t topRowY = legacyLayout.rowY(row++);
        lock30FpsCheckbox = new LegacyOptionCheckbox(BUTTON_LOCK_30FPS, x, topRowY, halfW, h,
            uiText("Lock 30 FPS"), settings->pspLock30Fps);
        starsCheckbox = new LegacyOptionCheckbox(BUTTON_STARS, x + halfW + splitGap, topRowY, rightW, h,
            uiText("Stars"), settings->ofStars);
        controlList.push_back(lock30FpsCheckbox);
        controlList.push_back(starsCheckbox);

        const int_t lightRowY = legacyLayout.rowY(row++);
        smoothLightingCheckbox = new LegacyOptionCheckbox(BUTTON_SMOOTH_LIGHTING, x, lightRowY, halfW, h,
            uiText("Smooth Lighting"), legacySmoothLightingChecked(settings->ofAoLevel));
        dynamicLightsCheckbox = new LegacyOptionCheckbox(BUTTON_DYNAMIC_LIGHTS, x + halfW + splitGap, lightRowY, rightW, h,
            uiText("Dynamic Lights"), settings->dynamicLights);
        controlList.push_back(smoothLightingCheckbox);
        controlList.push_back(dynamicLightsCheckbox);

        const int_t bobRainRowY = legacyLayout.rowY(row++);
        viewBobbingCheckbox = new LegacyOptionCheckbox(BUTTON_VIEW_BOBBING, x, bobRainRowY, halfW, h,
            uiText("View Bobbing"), settings->viewBobbing);
        rainSnowCheckbox = new LegacyOptionCheckbox(BUTTON_RAIN_SNOW, x + halfW + splitGap, bobRainRowY, rightW, h,
            uiText("Rain & Snow"), settings->ofRain != 3);
        controlList.push_back(viewBobbingCheckbox);
        controlList.push_back(rainSnowCheckbox);

        const int_t toggleRowY = legacyLayout.rowY(row++);
        cloudsCheckbox = new LegacyOptionCheckbox(BUTTON_CLOUDS, x, toggleRowY, halfW, h,
            uiText("Render Clouds"), legacyCloudsChecked(settings->ofClouds));
        fogCheckbox = new LegacyOptionCheckbox(BUTTON_FOG, x + halfW + splitGap, toggleRowY, rightW, h,
            uiText("Fog"), legacyFogChecked(settings->ofFogOff));
        controlList.push_back(cloudsCheckbox);
        controlList.push_back(fogCheckbox);

        controlList.push_back(new LegacyOptionSlider(BUTTON_RENDER_DISTANCE, x, legacyLayout.rowY(row++), w, h,
            settings, EnumOptions::RENDER_DISTANCE_FINE));

        const int_t footerY = legacyLayout.rowY(row);
        controlList.push_back(new LegacyGuiButton(BUTTON_PSP_NEXT_PAGE, x, footerY, halfW, h,
            "Audio / Brillo >"));
        controlList.push_back(new LegacyGuiButton(BUTTON_DONE, x + halfW + splitGap, footerY, rightW, h,
            uiText("Done")));
    }
    else
    {
        pocketOptimizationsCheckbox = nullptr;
        graphicsCheckbox = nullptr;
        lock30FpsCheckbox = nullptr;
        smoothLightingCheckbox = nullptr;
        dynamicLightsCheckbox = nullptr;
        viewBobbingCheckbox = nullptr;
        cloudsCheckbox = nullptr;
        fogCheckbox = nullptr;
        rainSnowCheckbox = nullptr;
        starsCheckbox = nullptr;

        controlList.push_back(new LegacyOptionSlider(100, x, legacyLayout.rowY(row++), w, h,
            settings, EnumOptions::MUSIC));
        controlList.push_back(new LegacyOptionSlider(101, x, legacyLayout.rowY(row++), w, h,
            settings, EnumOptions::SOUND));
        controlList.push_back(new LegacyOptionSlider(BUTTON_BRIGHTNESS, x, legacyLayout.rowY(row++), w, h,
            settings, EnumOptions::BRIGHTNESS));

        const int_t footerGap = 6;
        const int_t halfW = (w - footerGap) / 2;
        const int_t rightW = w - halfW - footerGap;
        const int_t footerY = legacyLayout.rowY(row);
        controlList.push_back(new LegacyGuiButton(BUTTON_PSP_PREV_PAGE, x, footerY, halfW, h,
            "< Graficos"));
        controlList.push_back(new LegacyGuiButton(BUTTON_DONE, x + halfW + footerGap, footerY, rightW, h,
            uiText("Done")));
    }
#else
    pocketOptimizationsCheckbox = new LegacyOptionCheckbox(BUTTON_POCKET_OPTIMIZATIONS, x, legacyLayout.rowY(row++), w, h,
        "Pocket Optimizations", settings->pocketOptimizations);
    controlList.push_back(pocketOptimizationsCheckbox);

#if defined(CTR_PLATFORM)
    // Fancy Graphics is hidden on 3DS (it blacks the screen out).
    graphicsCheckbox = nullptr;
    lock30FpsCheckbox = nullptr;
#else
    graphicsCheckbox = new LegacyOptionCheckbox(BUTTON_GRAPHICS, x, legacyLayout.rowY(row++), w, h,
        uiText("Fancy Graphics"), settings->fancyGraphics);
    controlList.push_back(graphicsCheckbox);
    lock30FpsCheckbox = nullptr;
#endif
    smoothLightingCheckbox = new LegacyOptionCheckbox(BUTTON_SMOOTH_LIGHTING, x, legacyLayout.rowY(row++), w, h,
        uiText("Smooth Lighting"), legacySmoothLightingChecked(settings->ofAoLevel));
    dynamicLightsCheckbox = new LegacyOptionCheckbox(BUTTON_DYNAMIC_LIGHTS, x, legacyLayout.rowY(row++), w, h,
        uiText("Dynamic Lights"), settings->dynamicLights);
    viewBobbingCheckbox = new LegacyOptionCheckbox(BUTTON_VIEW_BOBBING, x, legacyLayout.rowY(row++), w, h,
        uiText("View Bobbing"), settings->viewBobbing);

    controlList.push_back(smoothLightingCheckbox);
    controlList.push_back(dynamicLightsCheckbox);
    controlList.push_back(viewBobbingCheckbox);

#if !(PLATFORM_PS2 || PLATFORM_WII)
#if defined(CTR_PLATFORM)
    cloudsCheckbox = new LegacyOptionCheckbox(BUTTON_CLOUDS, x, legacyLayout.rowY(row++), w, h,
        uiText("Render Clouds"), legacyCloudsChecked(settings->ofClouds));
    controlList.push_back(cloudsCheckbox);
    fogCheckbox = new LegacyOptionCheckbox(BUTTON_FOG, x, legacyLayout.rowY(row++), w, h,
        uiText("Fog"), legacyFogChecked(settings->ofFogOff));
    controlList.push_back(fogCheckbox);
#else
    // Pair Render Clouds and Fog on one row so the Video Output button below
    // keeps plenty of room even on low-resolution (e.g. 320x240) canvases.
    const int_t splitGap = 6;
    const int_t cloudsW = std::min<int_t>(124, (w - splitGap) * 60 / 100);
    const int_t fogW = w - cloudsW - splitGap;
    const int_t toggleRowY = legacyLayout.rowY(row++);
    cloudsCheckbox = new LegacyOptionCheckbox(BUTTON_CLOUDS, x, toggleRowY, cloudsW, h,
        uiText("Render Clouds"), legacyCloudsChecked(settings->ofClouds));
    fogCheckbox = new LegacyOptionCheckbox(BUTTON_FOG, x + cloudsW + splitGap, toggleRowY, fogW, h,
        uiText("Fog"), legacyFogChecked(settings->ofFogOff));
    controlList.push_back(cloudsCheckbox);
    controlList.push_back(fogCheckbox);
#endif
#else
    cloudsCheckbox = nullptr;
    fogCheckbox = nullptr;
#endif

#if PLATFORM_WII
    // The vertical copy filter is what reads as "anti-aliasing" on the Wii:
    // it steadies a 480i picture at the cost of a vertical blur.
    deflickerCheckbox = new LegacyOptionCheckbox(BUTTON_DEFLICKER, x, legacyLayout.rowY(row++), w, h,
        uiText("Deflicker Filter"), settings->wiiDeflicker);
    controlList.push_back(deflickerCheckbox);
#else
    deflickerCheckbox = nullptr;
#endif

    controlList.push_back(new LegacyOptionSlider(BUTTON_RENDER_DISTANCE, x, legacyLayout.rowY(row++), w, h,
        settings, EnumOptions::RENDER_DISTANCE_FINE));
#if !defined(CTR_PLATFORM)
    controlList.push_back(new LegacyOptionSlider(BUTTON_BRIGHTNESS, x, legacyLayout.rowY(row++), w, h,
        settings, EnumOptions::BRIGHTNESS));
#endif
#if PLATFORM_PS2 || PLATFORM_PC
    controlList.push_back(new LegacyVideoOutputSlider(BUTTON_VIDEO_OUTPUT, x, legacyLayout.rowY(row++), w, h,
        settings));
#endif
#if PLATFORM_PS2
    const int_t footerGap = 6;
    const int_t tuningW = (w - footerGap) / 2;
    const int_t doneW = w - tuningW - footerGap;
    const int_t footerY = legacyLayout.rowY(row);
    controlList.push_back(new LegacyGuiButton(BUTTON_PS2_TUNING, x, footerY, tuningW, h,
        uiText("PS2 Tuning...")));
    controlList.push_back(new LegacyGuiButton(BUTTON_DONE, x + tuningW + footerGap, footerY, doneW, h,
        uiText("Done")));
#else
    controlList.push_back(new LegacyGuiButton(BUTTON_DONE, x, legacyLayout.rowY(row), w, h, uiText("Done")));
#endif
#endif
}

void LegacyVideoOptions::syncCheckboxes()
{
    if (pocketOptimizationsCheckbox != nullptr)
        pocketOptimizationsCheckbox->setChecked(settings->pocketOptimizations);
    if (graphicsCheckbox != nullptr)
        graphicsCheckbox->setChecked(settings->fancyGraphics);
    if (smoothLightingCheckbox != nullptr)
        smoothLightingCheckbox->setChecked(legacySmoothLightingChecked(settings->ofAoLevel));
    if (dynamicLightsCheckbox != nullptr)
        dynamicLightsCheckbox->setChecked(settings->dynamicLights);
    if (viewBobbingCheckbox != nullptr)
        viewBobbingCheckbox->setChecked(settings->viewBobbing);
    if (cloudsCheckbox != nullptr)
        cloudsCheckbox->setChecked(legacyCloudsChecked(settings->ofClouds));
    if (fogCheckbox != nullptr)
        fogCheckbox->setChecked(legacyFogChecked(settings->ofFogOff));
    if (deflickerCheckbox != nullptr)
        deflickerCheckbox->setChecked(settings->wiiDeflicker);
    if (lock30FpsCheckbox != nullptr)
        lock30FpsCheckbox->setChecked(settings->pspLock30Fps);
#if PLATFORM_PSP
    if (rainSnowCheckbox != nullptr)
        rainSnowCheckbox->setChecked(settings->ofRain != 3);
    if (starsCheckbox != nullptr)
        starsCheckbox->setChecked(settings->ofStars);
#endif
}

void LegacyVideoOptions::actionPerformed(GuiButton *button)
{
    if (button == nullptr || !button->enabled)
        return;

    switch (button->id)
    {
    case BUTTON_POCKET_OPTIMIZATIONS:
#if !PLATFORM_PSP
        settings->setOptionValue(EnumOptions::POCKET_OPTIMIZATIONS, 1);
        settings->saveOptions();
        syncCheckboxes();
#endif
        return;
    case BUTTON_GRAPHICS:
        settings->setOptionValue(EnumOptions::GRAPHICS, 1);
        settings->saveOptions();
        syncCheckboxes();
        return;
    case BUTTON_SMOOTH_LIGHTING:
        settings->setOptionFloatValue(EnumOptions::AO_LEVEL,
            legacySmoothLightingToggleValue(settings->ofAoLevel));
        settings->saveOptions();
        syncCheckboxes();
        return;
    case BUTTON_DYNAMIC_LIGHTS:
        settings->setOptionValue(EnumOptions::DYNAMIC_LIGHTS, 1);
        settings->saveOptions();
        syncCheckboxes();
        return;
    case BUTTON_VIEW_BOBBING:
        settings->setOptionValue(EnumOptions::VIEW_BOBBING, 1);
        settings->saveOptions();
        syncCheckboxes();
        return;
    case BUTTON_CLOUDS:
        settings->ofClouds = legacyCloudsToggledValue(settings->ofClouds);
        settings->saveOptions();
        syncCheckboxes();
        return;
    case BUTTON_FOG:
        settings->ofFogOff = legacyFogToggledOff(settings->ofFogOff);
        settings->saveOptions();
        syncCheckboxes();
        return;
    case BUTTON_DEFLICKER:
        settings->wiiDeflicker = !settings->wiiDeflicker;
        PlatformUserSettings::setDisplayDeflicker(settings->wiiDeflicker);
        settings->saveOptions();
        syncCheckboxes();
        return;
#if PLATFORM_PSP
    case BUTTON_LOCK_30FPS:
        settings->pspLock30Fps = !settings->pspLock30Fps;
        renderPspSetLock30Fps(settings->pspLock30Fps);
        settings->saveOptions();
        syncCheckboxes();
        return;
    case BUTTON_RAIN_SNOW:
        settings->ofRain = (settings->ofRain == 3) ? 1 : 3;
        settings->saveOptions();
        syncCheckboxes();
        return;
    case BUTTON_STARS:
        settings->ofStars = !settings->ofStars;
        settings->saveOptions();
        syncCheckboxes();
        return;
    case BUTTON_PSP_NEXT_PAGE:
        pspPage = 1;
        for (GuiButton *btn : controlList)
            delete btn;
        controlList.clear();
        initGui();
        selectedControlIndex = 0;
        syncLegacySelection();
        return;
    case BUTTON_PSP_PREV_PAGE:
        pspPage = 0;
        for (GuiButton *btn : controlList)
            delete btn;
        controlList.clear();
        initGui();
        selectedControlIndex = 0;
        syncLegacySelection();
        return;
#endif
#if PLATFORM_PS2
    case BUTTON_PS2_TUNING:
        settings->saveOptions();
        mc->displayGuiScreen(new GuiPs2TuningSettings(this, settings, backgroundMode));
        return;
#endif
    case BUTTON_DONE:
        returnToParent();
        return;
    default:
        return;
    }
}

#if PLATFORM_PSP
void LegacyVideoOptions::onLegacyPageStep(int_t direction)
{
    const int_t targetPage = (direction > 0) ? 1 : 0;
    if (targetPage != pspPage)
    {
        pspPage = targetPage;
        for (GuiButton *btn : controlList)
            delete btn;
        controlList.clear();
        initGui();
        selectedControlIndex = 0;
        syncLegacySelection();
        if (mc != nullptr && mc->sndManager != nullptr)
            mc->sndManager->playSoundFX("random.click", 1.0f, 1.0f);
    }
}
#endif

void LegacyVideoOptions::drawScreen(int_t mouseX, int_t mouseY, float_t partialTick)
{
    drawLegacyBackground(partialTick);
    updateLegacyPointerHover(mouseX, mouseY);
    GuiScreen::drawScreen(mouseX, mouseY, partialTick);
    drawVideoResetBanner(this, fontRenderer, width, videoResetFeedbackTicks);
}
