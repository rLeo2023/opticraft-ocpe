#pragma once

#include "LegacyOptionsScreen.h"
#include "platform/VideoOutputModePolicy.h"

class GuiButton;
class LegacyOptionCheckbox;
class LegacyOptionSlider;

class LegacyVideoOptions : public LegacyOptionsScreen
{
public:
    LegacyVideoOptions(GuiScreen *parent, GameSettings *settings,
        LegacyOptionsBackgroundMode backgroundMode = LegacyOptionsBackgroundMode::Panorama);
    void initGui() override;
    void updateScreen() override;
    void drawScreen(int_t mouseX, int_t mouseY, float_t partialTick) override;

protected:
    void actionPerformed(GuiButton *button) override;
#if PLATFORM_PSP
    void onLegacyPageStep(int_t direction) override;
    bool showsPageLRHints() const override { return true; }
#endif

private:
    void syncCheckboxes();

    LegacyOptionCheckbox *pocketOptimizationsCheckbox;
    LegacyOptionCheckbox *graphicsCheckbox;
    LegacyOptionCheckbox *smoothLightingCheckbox;
    LegacyOptionCheckbox *dynamicLightsCheckbox;
    LegacyOptionCheckbox *viewBobbingCheckbox;
    LegacyOptionCheckbox *cloudsCheckbox;
    LegacyOptionCheckbox *fogCheckbox;
    // Wii only: the EFB->XFB deflicker filter; null elsewhere.
    LegacyOptionCheckbox *deflickerCheckbox;
    LegacyOptionCheckbox *lock30FpsCheckbox;
#if PLATFORM_PSP
    LegacyOptionCheckbox *rainSnowCheckbox;
    LegacyOptionCheckbox *starsCheckbox;
    int_t pspPage;
#endif
    VideoResetComboTracker videoResetTracker;
    int_t videoResetFeedbackTicks;
};
